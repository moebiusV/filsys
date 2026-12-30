/* test_ufs.c - test_matrix: UFS: systems' flavours, check hashes, Solaris, device numbers.
 *
 * SPDX-License-Identifier: ISC */
#include "test_matrix.h"

/* A UFS volume with no whole block free: a short file still grows into the
 * fragments beside it, or elsewhere, and its neighbours keep their bytes. */
/* FreeBSD refuses a volume whose CGSIZE is over its block size: the header,
 * UFS1's tables, the two maps and one word.  A small block and enough sectors
 * fill a group to the last fragment. */
void test_ufs_cgsize(void) {
    static const struct { int edition, at, hdr; } u[] = {
        { FILSYS_UFS1, 8192, 168 + 6 + 4 }, { FILSYS_UFS2, 65536, 168 + 4 },
    };
    for (size_t i = 0; i < sizeof u / sizeof u[0]; i++) {
        const char *img = "test_matrix_cgsize.img";
        int fd = open(img, O_RDWR | O_CREAT | O_TRUNC, 0666);
        filsys_mkfs_opts_t opts = {0};
        opts.blocks = 400000;
        opts.bsize = 4096;
        uint64_t written = 0;
        const char *err = NULL;
        uint8_t sb[1536];
        int made = fd >= 0 && ftruncate(fd, 400000L * 512) == 0 &&
                   filsys_mkfs(u[i].edition, &filsys_io_file, fd, 0, &opts,
                               &written, &err) == 0 &&
                   pread(fd, sb, sizeof sb, u[i].at) == (ssize_t)sizeof sb;
        ok("ufs cgsize mkfs", made);
        if (made) {
            const byte_order_ops_t *bo = filsys_getformat(u[i].edition).bo;
            uint32_t ipg = bo->get32(sb + 184), fpg = bo->get32(sb + 188);
            ok(u[i].edition == FILSYS_UFS1 ? "ufs1 group header fits a block"
                                           : "ufs2 group header fits a block",
               u[i].hdr + (ipg + 7) / 8 + (fpg + 7) / 8 <= bo->get32(sb + 48));
        }
        if (fd >= 0)
            close(fd);
        unlink(img);
    }
}

/* The last group's cylinder count follows the flavour: 0 for the plain 4.4BSD
 * form and OpenBSD, 1 for NetBSD and FreeBSD; and findfs names the flavour
 * back from the marks mkfs left, for UFS1 and UFS2 alike. */
/* Whose volume it is decides how it is written: each system keeps its
 * fs_flags in its own place, and what its journals and check hashes would
 * make of a write that does not keep them.  A volume made for each system is
 * opened for writing with the flags of that system set, one at a time. */
static int ufs_writable_with(int ed, int flavor, int blocks, off_t sbat, int at,
                             uint32_t value, const char *img) {
    int fd = open(img, O_RDWR | O_CREAT | O_TRUNC, 0666);
    filsys_mkfs_opts_t opts = {0};
    opts.blocks = (uint64_t)blocks;
    opts.flavor = flavor;
    uint64_t written = 0;
    const char *err = NULL;
    int made = fd >= 0 && ftruncate(fd, (off_t)blocks * 512) == 0 &&
               filsys_mkfs(ed, &filsys_io_file, fd, 0, &opts, &written, &err) == 0;
    const byte_order_ops_t *bo = filsys_getformat(ed).bo;
    uint8_t w[4];
    bo->put32(w, value);
    made = made && pwrite(fd, w, 4, sbat + at) == 4;
    if (fd >= 0)
        close(fd);
    if (!made)
        return -1;
    filsys_t *fs;
    int rc = filsys_open(&fs, ed, img, 0, 0, 0, 0, NULL);
    if (rc == 0)
        filsys_close(fs);
    return rc == 0;
}

void test_ufs_flags_by_system(void) {
    static const struct {
        int ed, flavor, at;
        uint32_t value;
        int writable;
        const char *what;
    } t[] = {
        { FILSYS_UFS2, FILSYS_FLAVOR_FREEBSD, 1312, 0x2, 1, "soft updates" },
        { FILSYS_UFS2, FILSYS_FLAVOR_FREEBSD, 1312, 0x100, 1, "NFSv4 ACLs" },
        { FILSYS_UFS2, FILSYS_FLAVOR_FREEBSD, 1312, 0x8, 0, "the soft-updates journal" },
        { FILSYS_UFS2, FILSYS_FLAVOR_FREEBSD, 1312, 0x40, 0, "gjournal" },
        { FILSYS_UFS2, FILSYS_FLAVOR_FREEBSD, 1308, 0x7, 1, "check hashes of superblock, groups and inodes (kept up)" },
        { FILSYS_UFS2, FILSYS_FLAVOR_FREEBSD, 1308, 0x1f, 0, "check hashes of directories and indirect blocks" },
        { FILSYS_UFS1, FILSYS_FLAVOR_FREEBSD, 1312, 0x2, 1, "soft updates" },
        { FILSYS_UFS1, FILSYS_FLAVOR_FREEBSD, 1312, 0x8, 0, "the soft-updates journal" },
        { FILSYS_UFS2, FILSYS_FLAVOR_NETBSD, 1312, 0x2, 1, "soft updates" },
        /* one byte at 211; from 4.5 on 1312 counts inodes being freed */
        { FILSYS_UFS1, FILSYS_FLAVOR_FREEBSD45, 211, 0x2, 1, "soft updates" },
        { FILSYS_UFS1, FILSYS_FLAVOR_FREEBSD45, 211, 0x8, 0, "an unknown flag" },
        { FILSYS_UFS1, FILSYS_FLAVOR_FREEBSD45, 1312, 0x8, 1, "inodes pending at 1312" },
        { FILSYS_UFS1, FILSYS_FLAVOR_FREEBSD22, 211, 0x2, 1, "soft updates" },
        { FILSYS_UFS1, FILSYS_FLAVOR_FREEBSD22, 211, 0x8, 0, "an unknown flag" },
        { FILSYS_UFS2, FILSYS_FLAVOR_NETBSD, 1312, 0x100, 0, "WAPBL, the log" },
        { FILSYS_UFS2, FILSYS_FLAVOR_NETBSD, 1312, 0x200, 0, "in-filesystem quotas" },
        { FILSYS_UFS1, FILSYS_FLAVOR_NETBSD, 1312, 0x100, 0, "WAPBL, the log" },
        /* OpenBSD's flags are at 1308; what is at 1312 is the time of its fsck */
        { FILSYS_UFS2, FILSYS_FLAVOR_OPENBSD, 1312, 0x5f000000, 1, "fs_fscktime" },
        { FILSYS_UFS2, FILSYS_FLAVOR_OPENBSD, 1308, 0x10, 0, "a flag it does not have" },
        { FILSYS_UFS1, FILSYS_FLAVOR_OPENBSD, 1312, 0x5f000000, 1, "fs_fscktime" },
        /* plain 4.4BSD has no flags there: anything but unclean is some other system's */
        { FILSYS_UFS1, FILSYS_FLAVOR_44BSD, 1308, 0x1, 1, "the unclean flag at 1308" },
        { FILSYS_UFS1, FILSYS_FLAVOR_44BSD, 1308, 0x8, 0, "an unknown flag at 1308" },
        { FILSYS_UFS1, FILSYS_FLAVOR_44BSD, 1312, 0x8, 1, "a count at 1312, not yet flags," },
    };
    for (size_t k = 0; k < sizeof t / sizeof t[0]; k++) {
        const char *img = "test_matrix_flags.img";
        int blocks = t[k].ed == FILSYS_UFS2 ? 70000 : 8000;
        off_t sbat = t[k].ed == FILSYS_UFS2 ? 65536 : 8192;
        int r = ufs_writable_with(t[k].ed, t[k].flavor, blocks, sbat, t[k].at,
                                  t[k].value, img);
        char what[128];
        snprintf(what, sizeof what, "%s %s volume with %s is %s",
                 t[k].ed == FILSYS_UFS2 ? "ufs2" : "ufs1", ffs_flavor_name(t[k].flavor),
                 t[k].what, t[k].writable ? "writable" : "refused for writing");
        ok(what, r == t[k].writable);
        unlink(img);
    }
}

/* A new image of `blocks` 512-byte blocks; the descriptor, or -1. */
static int survey_image(const char *img, int edition, int blocks, int flavor) {
    int fd = open(img, O_RDWR | O_CREAT | O_TRUNC, 0666);
    filsys_mkfs_opts_t opts = {0};
    opts.blocks = blocks;
    opts.flavor = flavor;
    uint64_t written = 0;
    const char *err = NULL;
    if (fd >= 0 && (ftruncate(fd, (off_t)blocks * 512) ||
                    filsys_mkfs(edition, &filsys_io_file, fd, 0, &opts, &written, &err))) {
        close(fd);
        return -1;
    }
    return fd;
}

/* Whether `img` holds the bytes of `was`, of `n` bytes. */
static int image_still(const char *img, const uint8_t *was, size_t n) {
    uint8_t *now = malloc(n);
    int fd = open(img, O_RDONLY);
    int same = now && fd >= 0 && pread(fd, now, n, 0) == (ssize_t)n &&
               !memcmp(now, was, n);
    if (fd >= 0)
        close(fd);
    free(now);
    return same;
}

/* The errno of a read-write open of `img` with `system` named. */
static int open_named(filsys_t **fs, int ed, const char *img, const char *system) {
    const char *err = NULL;
    return filsys_open_disk_system(fs, ed, img, 0, 0, 0, 0, NULL, NULL, 0, NULL, 0,
                                   &err, FILSYS_SLICE_NONE, NULL, system);
}

/* A system named before the open decides how the volume is written: the flags
 * of the others do not stand against it, and a name that cannot be is refused
 * with nothing written. */
void test_ufs_system_named(void) {
    const char *img = "test_matrix_named.img";
    const size_t n = 8000 * 512;
    int fd = survey_image(img, FILSYS_UFS1, 8000, FILSYS_FLAVOR_NETBSD);
    uint8_t *was = malloc(n);
    /* 1308: nothing to NetBSD, another system's flags to whoever else it may be */
    uint8_t w[4];
    filsys_getformat(FILSYS_UFS1).bo->put32(w, 0x8);
    int made = fd >= 0 && was && pwrite(fd, w, 4, 8192 + 1308) == 4 &&
               pread(fd, was, n, 0) == (ssize_t)n;
    if (fd >= 0)
        close(fd);
    filsys_t *fs = NULL;
    ok("system named: an unknown name is refused, nothing written",
       made && open_named(&fs, FILSYS_UFS1, img, "plan9") == -EINVAL &&
       image_still(img, was, n));
    ok("system named: one the format rules out is refused, nothing written",
       made && open_named(&fs, FILSYS_UFS1, img, "44bsd") == -EPERM &&
       image_still(img, was, n));
    ok("system named: another system's flags keep it from being written",
       made && open_named(&fs, FILSYS_UFS1, img, NULL) == -EROFS);
    int open_as = made && open_named(&fs, FILSYS_UFS1, img, "netbsd") == 0;
    ok("system named: naming NetBSD opens it for writing, as NetBSD's",
       open_as && filsys_systems(fs) == 1u << FILSYS_FLAVOR_NETBSD);
    if (open_as)
        filsys_close(fs);
    free(was);
    unlink(img);
}

/* A read-write open and close of a volume made for `flavor`, with FS_UNCLEAN
 * left set; then whether that is cleared, and fs_mtime written. */
static int mount_marks(int flavor, int *unclean, uint64_t *mtime) {
    const char *img = "test_matrix_mtime.img";
    const off_t sbat = 65536;
    int fd = survey_image(img, FILSYS_UFS2, 70000, flavor);
    const byte_order_ops_t *bo = filsys_getformat(FILSYS_UFS2).bo;
    uint8_t w[8] = {0}, old = 0;
    int made = fd >= 0 && pread(fd, w, 4, sbat + 1312) == 4 &&
               pread(fd, &old, 1, sbat + 211) == 1;
    bo->put32(w, bo->get32(w) | 1);
    old |= 1;
    made = made && pwrite(fd, w, 4, sbat + 1312) == 4 &&
           pwrite(fd, &old, 1, sbat + 211) == 1;
    memset(w, 0, sizeof w);
    made = made && pwrite(fd, w, 8, sbat + 1208) == 8;
    filsys_t *fs = NULL;
    made = made && filsys_open(&fs, FILSYS_UFS2, img, 0, 0, 0, 0, NULL) == 0 &&
           filsys_close(fs) == 0;
    uint8_t after[4];
    made = made && pread(fd, after, 4, sbat + 1312) == 4 &&
           pread(fd, &old, 1, sbat + 211) == 1 && pread(fd, w, 8, sbat + 1208) == 8;
    *unclean = made ? (int)((bo->get32(after) | old) & 1) : -1;
    *mtime = made ? (uint64_t)bo->get32(w) | bo->get32(w + 4) : 0;
    if (fd >= 0)
        close(fd);
    unlink(img);
    return made;
}

/* Mounting leaves what the system's own mount would. */
void test_ufs_mount_marks(void) {
    int unclean = -1;
    uint64_t mtime = 0;
    ok("mount marks: FreeBSD's volume loses FS_UNCLEAN and gets fs_mtime",
       mount_marks(FILSYS_FLAVOR_FREEBSD, &unclean, &mtime) && !unclean && mtime);
    ok("mount marks: NetBSD's gets no fs_mtime",
       mount_marks(FILSYS_FLAVOR_NETBSD, &unclean, &mtime) && !unclean && !mtime);
}

/* Set inode `ino`'s chflags word on disk, in the first group of a little-endian
 * volume. */
static int set_flags(int fd, int ed, uint32_t ino, uint32_t flags) {
    const off_t sbat = ed == FILSYS_UFS2 ? 65536 : 8192;
    const byte_order_ops_t *bo = &bo_le;
    uint8_t a[4], b[4], w[4];
    if (pread(fd, a, 4, sbat + 16) != 4 || pread(fd, b, 4, sbat + 52) != 4)
        return 0;
    off_t at = (off_t)bo->get32(a) * bo->get32(b) +
               (off_t)ino * (ed == FILSYS_UFS2 ? 256 : 128) +
               (ed == FILSYS_UFS2 ? 88 : 100);
    bo->put32(w, flags);
    return pwrite(fd, w, 4, at) == 4;
}

/* What chflags marks is refused as the BSDs' own kernels refuse it. */
static void chflags_on(int ed) {
    const char *img = "test_matrix_chflags.img";
    const char *v = ed == FILSYS_UFS2 ? "ufs2" : "ufs1";
    int fd = survey_image(img, ed, ed == FILSYS_UFS2 ? 70000 : 8000,
                          FILSYS_FLAVOR_NETBSD);
    filsys_t *fs = NULL;
    uint32_t imm = 0, app = 0, idir = 0, adir = 0, plain = 0, x = 0;
    int made = fd >= 0 && filsys_open(&fs, ed, img, 0, 0, 0, 0, NULL) == 0;
    made = made && filsys_create(fs, "/imm", 0644, 0, 0, &imm) == 0 &&
           filsys_create(fs, "/app", 0644, 0, 0, &app) == 0 &&
           filsys_create(fs, "/plain", 0644, 0, 0, &plain) == 0 &&
           filsys_mkdir(fs, "/idir", 0755, 0, 0) == 0 &&
           filsys_mkdir(fs, "/adir", 0755, 0, 0) == 0 &&
           filsys_create(fs, "/idir/x", 0644, 0, 0, &x) == 0 &&
           filsys_create(fs, "/adir/x", 0644, 0, 0, &x) == 0 &&
           filsys_lookup(fs, "/idir", &idir, NULL) == 0 &&
           filsys_lookup(fs, "/adir", &adir, NULL) == 0 &&
           filsys_write_ino(fs, app, "a", 1, 0) == 1;
    if (fs)
        filsys_close(fs);
    /* UF_IMMUTABLE, SF_APPEND, SF_IMMUTABLE, UF_APPEND */
    made = made && set_flags(fd, ed, imm, 0x2) && set_flags(fd, ed, app, 0x40000) &&
           set_flags(fd, ed, idir, 0x20000) && set_flags(fd, ed, adir, 0x4);
    fs = NULL;
    made = made && filsys_open(&fs, ed, img, 0, 0, 0, 0, NULL) == 0;
    static const int64_t now[2] = { 1, 1 };
    filsys_stat_t st = {0};
    char what[96];
    snprintf(what, sizeof what, "chflags %s: an immutable file is not changed", v);
    ok(what, made && filsys_stat_ino(fs, imm, &st) == 0 && st.flags == 0x2 &&
       filsys_write_ino(fs, imm, "b", 1, 0) == -EPERM &&
       filsys_truncate_ino(fs, imm, 0) == -EPERM &&
       filsys_chmod_ino(fs, imm, 0600) == -EPERM &&
       filsys_chown_ino(fs, imm, 1, 1) == -EPERM &&
       filsys_utimens_ino(fs, imm, now) == -EPERM);
    snprintf(what, sizeof what, "chflags %s: nor linked, renamed or removed", v);
    ok(what, made && filsys_link(fs, "/imm", "/imm2") == -EPERM &&
       filsys_rename(fs, "/imm", "/imm2", 0, 0) == -EPERM &&
       filsys_rename(fs, "/plain", "/imm", 0, 0) == -EPERM &&
       filsys_unlink(fs, "/imm", 0) == -EPERM);
    snprintf(what, sizeof what, "chflags %s: an append-only file grows at its end only", v);
    ok(what, made && filsys_write_ino(fs, app, "b", 1, 0) == -EPERM &&
       filsys_write_ino(fs, app, "b", 1, 1) == 1 &&
       filsys_truncate_ino(fs, app, 0) == -EPERM &&
       filsys_chmod_ino(fs, app, 0600) == -EPERM &&
       filsys_rename(fs, "/app", "/app2", 0, 0) == -EPERM &&
       filsys_unlink(fs, "/app", 0) == -EPERM);
    snprintf(what, sizeof what, "chflags %s: an immutable directory keeps its entries", v);
    ok(what, made && filsys_create(fs, "/idir/new", 0644, 0, 0, &x) == -EPERM &&
       filsys_mkdir(fs, "/idir/d", 0755, 0, 0) == -EPERM &&
       filsys_symlink(fs, "t", "/idir/s") == -EPERM &&
       filsys_link(fs, "/plain", "/idir/l") == -EPERM &&
       filsys_rename(fs, "/plain", "/idir/p", 0, 0) == -EPERM &&
       filsys_unlink(fs, "/idir/x", 0) == -EPERM &&
       filsys_rmdir(fs, "/idir") == -EPERM);
    snprintf(what, sizeof what, "chflags %s: an append-only directory only gains them", v);
    ok(what, made && filsys_create(fs, "/adir/new", 0644, 0, 0, &x) == 0 &&
       filsys_unlink(fs, "/adir/x", 0) == -EPERM &&
       filsys_rename(fs, "/adir/x", "/x", 0, 0) == -EPERM &&
       filsys_rename(fs, "/plain", "/adir/x", 0, 0) == -EPERM &&
       filsys_rename(fs, "/plain", "/adir/p", 0, 0) == 0);
    snprintf(what, sizeof what, "chflags %s: and the volume checks clean", v);
    ok(what, made && filsys_check(fs) == 0);
    if (fs)
        filsys_close(fs);
    if (fd >= 0)
        close(fd);
    unlink(img);
}

void test_ufs_chflags(void) {
    chflags_on(FILSYS_UFS1);
    chflags_on(FILSYS_UFS2);
}

/* OpenBSD's UFS2 flags are where FreeBSD says which check hashes it keeps:
 * whatever flags are set, the volume is OpenBSD's, and writing or repairing
 * it leaves the places of FreeBSD's hashes (superblock 1304, group 132, inode
 * 244) alone. */
void test_ufs2_openbsd_flags_no_hashes(void) {
    static const uint32_t flags[] = { 0x01, 0x02, 0x04, 0x05, 0x07, 0x81 };
    const byte_order_ops_t *bo = filsys_getformat(FILSYS_UFS2).bo;
    for (size_t k = 0; k < sizeof flags / sizeof flags[0]; k++) {
        const char *img = "test_matrix_obsd.img";
        const off_t sbat = 65536;
        int fd = open(img, O_RDWR | O_CREAT | O_TRUNC, 0666);
        filsys_mkfs_opts_t opts = {0};
        opts.blocks = 70000;
        opts.flavor = FILSYS_FLAVOR_OPENBSD;
        uint64_t written = 0;
        const char *err = NULL;
        uint8_t w[4], sb[1536], hsb[4] = {0}, hcg[4] = {0}, a[4], b[4];
        int made = fd >= 0 && ftruncate(fd, (off_t)70000 * 512) == 0 &&
                   filsys_mkfs(FILSYS_UFS2, &filsys_io_file, fd, 0, &opts, &written, &err) == 0;
        bo->put32(w, flags[k]);
        made = made && pwrite(fd, w, 4, sbat + 1308) == 4 &&
               pread(fd, sb, sizeof sb, sbat) == (ssize_t)sizeof sb;
        off_t cg = made ? (off_t)bo->get32(sb + 12) * bo->get32(sb + 52) : 0;
        made = made && pread(fd, hsb, 4, sbat + 1304) == 4 && pread(fd, hcg, 4, cg + 132) == 4;

        char what[160], out[1024] = "";
        const char *const find[] = { "./findfs.filsys", "-V", img, NULL };
        if (made)
            run_argv(find, out, sizeof out);
        snprintf(what, sizeof what, "ufs2 -T openbsd with flags 0x%x is judged OpenBSD", flags[k]);
        ok(what, made && strstr(out, "made by: OpenBSD") != NULL && !strstr(out, "fs_metackhash"));

        /* written by the engine where the flags allow it, else by fsck */
        uint32_t ino = 0;
        filsys_t *fs = NULL;
        int wrote = 0;
        if (made && filsys_open(&fs, FILSYS_UFS2, img, 0, 0, 0, 0, NULL) == 0) {
            wrote = filsys_mkdir(fs, "/d", 0755, 0, 0) == 0 && filsys_walk(fs, 2, "d", &ino) == 0;
            filsys_close(fs);
        }
        if (made && (flags[k] & 0x04)) {
            const char *const fsck[] = { "./fsck.filsys", "-f", "-y", "-v", "ufs2", img, NULL };
            ok("ufs2 -T openbsd: fsck.filsys runs to the end", run_argv(fsck, out, sizeof out) >= 0);
        }
        int same = made && pread(fd, a, 4, sbat + 1304) == 4 && pread(fd, b, 4, cg + 132) == 4 &&
                   !memcmp(a, hsb, 4) && !memcmp(b, hcg, 4);
        if (same && wrote) {
            uint32_t ipg = bo->get32(sb + 184), fpg = bo->get32(sb + 188), inopb = bo->get32(sb + 120);
            off_t fsba = (off_t)(ino / ipg) * fpg + bo->get32(sb + 16) +
                         (off_t)((ino % ipg) / inopb) * bo->get32(sb + 56);
            off_t at = fsba * bo->get32(sb + 52) + (off_t)(ino % inopb) * 256 + 244;
            same = pread(fd, a, 4, at) == 4 && !a[0] && !a[1] && !a[2] && !a[3];
        }
        snprintf(what, sizeof what, "ufs2 -T openbsd with flags 0x%x: no check hash is written%s",
                 flags[k], wrote ? "" : " (not opened for writing)");
        ok(what, same && (wrote || (flags[k] & 0x06)));
        if (fd >= 0)
            close(fd);
        unlink(img);
    }
}

/* OpenBSD's fsck_ffs works the size of a cylinder group out from the
 * superblock (CGSIZE, sys/ufs/ffs/fs.h) and refuses any other: its struct cg is
 * 168 bytes, then a word, the old tables by cylinder (fs_cpg, fs_nrpos) and
 * the two maps.  At a small fragment size a few bytes left out show. */
void test_ufs_openbsd_cgsize(void) {
    static const uint32_t bsizes[] = { 4096, 8192, 32768, 65536 };
    static const int volumes[] = { 70000, 400000 };
    for (int ed = 0; ed < 2; ed++) {
        const int edition = ed ? FILSYS_UFS2 : FILSYS_UFS1;
        const off_t sbat = ed ? 65536 : 8192;
        const byte_order_ops_t *bo = filsys_getformat(edition).bo;
        for (size_t b = 0; b < sizeof bsizes / sizeof bsizes[0]; b++)
            for (size_t v = 0; v < sizeof volumes / sizeof volumes[0]; v++) {
                const char *img = "test_matrix_cgsize.img";
                int fd = open(img, O_RDWR | O_CREAT | O_TRUNC, 0666);
                filsys_mkfs_opts_t opts = {0};
                opts.blocks = (uint64_t)volumes[v];
                opts.bsize = bsizes[b];
                opts.flavor = FILSYS_FLAVOR_OPENBSD;
                uint64_t written = 0;
                const char *err = NULL;
                uint8_t sb[1536];
                int made = fd >= 0 && ftruncate(fd, (off_t)volumes[v] * 512) == 0 &&
                           filsys_mkfs(edition, &filsys_io_file, fd, 0, &opts, &written, &err) == 0 &&
                           pread(fd, sb, sizeof sb, sbat) == (ssize_t)sizeof sb;
                uint32_t want = 0, have = 0;
                if (made) {
                    uint32_t fsize = bo->get32(sb + 52), cpg = bo->get32(sb + 180);
                    want = 168 + 4 + cpg * 4 + cpg * bo->get32(sb + 1360) * 2 +
                           (bo->get32(sb + 184) + 7) / 8 + (bo->get32(sb + 188) + 7) / 8;
                    want = (want + fsize - 1) / fsize * fsize;
                    have = bo->get32(sb + 160);
                }
                char what[160];
                snprintf(what, sizeof what,
                         "%s -T openbsd -B %u, %d sectors: group size %u is fsck_ffs's %u",
                         ed ? "ufs2" : "ufs1", bsizes[b], volumes[v], have, want);
                ok(what, made && have == want && have <= bsizes[b]);
                if (fd >= 0)
                    close(fd);
                unlink(img);
            }
    }
}

/* The check hashes of a FreeBSD UFS2 volume: there as mkfs makes it and after
 * writing; fsck.filsys finds a wrong one in the superblock, a group or an
 * inode, and -y rewrites it; without FreeBSD's flag they are stale and are not
 * looked at. */
static int hashes_said(const char *img, const char *mode, int *wrong) {
    char out[4096];
    const char *const argv[] = { "./fsck.filsys", "-f", mode, "-v", "ufs2", img, NULL };
    int rc = run_argv(argv, out, sizeof out);
    *wrong = 0;
    for (const char *q = out; (q = strstr(q, "check hash wrong")) != NULL; q++)
        (*wrong)++;
    return rc < 0 ? 0 : strstr(out, "errors=0") != NULL;
}

void test_ufs2_check_hashes(void) {
    const char *img = "test_matrix_hash.img";
    const byte_order_ops_t *bo = filsys_getformat(FILSYS_UFS2).bo;
    int fd = open(img, O_RDWR | O_CREAT | O_TRUNC, 0666);
    filsys_mkfs_opts_t opts = {0};
    opts.blocks = 70000;
    opts.flavor = FILSYS_FLAVOR_FREEBSD;
    uint64_t written = 0;
    const char *err = NULL;
    uint8_t sb[1536], junk[65536];
    memset(junk, 0xa5, sizeof junk);    /* a disk that held something else */
    int made = fd >= 0 && ftruncate(fd, (off_t)70000 * 512) == 0;
    for (off_t o = 0; made && o + (off_t)sizeof junk <= (off_t)70000 * 512; o += sizeof junk)
        made = pwrite(fd, junk, sizeof junk, o) == (ssize_t)sizeof junk;
    made = made && filsys_mkfs(FILSYS_UFS2, &filsys_io_file, fd, 0, &opts, &written, &err) == 0 &&
               pread(fd, sb, sizeof sb, 65536) == (ssize_t)sizeof sb;
    ok("ufs2 -T freebsd: hashes of superblock, groups and inodes, with their flag",
       made && bo->get32(sb + 1308) == 7 && (bo->get32(sb + 1312) & 0x200) &&
       bo->get32(sb + 992 + (bo == &bo_be ? 4 : 0)) == 65536);
    int wrong = -1;
    int clean = made && hashes_said(img, "-n", &wrong);
    ok("ufs2 -T freebsd: a new volume's hashes are right", clean && wrong == 0);

    int copies = made;
    for (uint32_t cg = 0; copies && cg < bo->get32(sb + 44); cg++) {
        uint8_t c[8192];
        uint32_t n = bo->get32(sb + 104);
        off_t at = ((off_t)cg * bo->get32(sb + 188) + bo->get32(sb + 8)) * bo->get32(sb + 52);
        copies = n <= sizeof c && pread(fd, c, n, at) == (ssize_t)n;
        if (!copies)
            break;
        uint32_t was = bo->get32(c + 1304);
        bo->put32(c + 1304, 0);
        copies = was == ffs_crc32c(~(uint32_t)0, c, n) &&
                 bo->get32(c + 992 + (bo == &bo_be ? 4 : 0)) == (uint32_t)at;
    }
    ok("ufs2 -T freebsd: each superblock copy has its place and its hash", copies);

    filsys_t *fs = NULL;
    int wrote = 0;
    if (made && filsys_open(&fs, FILSYS_UFS2, img, 0, 0, 0, 0, NULL) == 0) {
        wrote = filsys_mkdir(fs, "/d", 0755, 0, 0) == 0 &&
                filsys_create(fs, "/d/f", 0644, 0, 0, NULL) == 0 &&
                filsys_write(fs, "/d/f", sb, sizeof sb, 0) == (int)sizeof sb;
        filsys_close(fs);
    }
    wrong = -1;
    clean = wrote && hashes_said(img, "-n", &wrong);
    ok("ufs2 -T freebsd: hashes right after writing", clean && wrong == 0);

    /* one byte of each kind of hash */
    off_t at[3] = { 65536 + 1304, 0, 0 };
    if (made) {
        off_t fsize = bo->get32(sb + 52);
        at[1] = bo->get32(sb + 12) * fsize + 132;
        at[2] = bo->get32(sb + 16) * fsize + 2 * 256 + 244;
    }
    int broke = made;
    for (int i = 0; broke && i < 3; i++) {
        uint8_t c;
        broke = pread(fd, &c, 1, at[i]) == 1;
        c ^= 0x55;
        broke = broke && pwrite(fd, &c, 1, at[i]) == 1;
    }
    wrong = -1;
    clean = broke && hashes_said(img, "-n", &wrong);
    ok("ufs2 -T freebsd: fsck -n finds the three wrong hashes and changes nothing",
       broke && !clean && wrong == 3);
    wrong = -1;
    if (broke)
        hashes_said(img, "-y", &wrong);
    ok("ufs2 -T freebsd: fsck -y is told of the three", wrong == 3);
    wrong = -1;
    clean = broke && hashes_said(img, "-n", &wrong);
    ok("ufs2 -T freebsd: and has rewritten them", clean && wrong == 0);

    /* FreeBSD's flag cleared (an older kernel had it): the hashes are stale */
    uint8_t zero[4] = {0}, c = 0x5a;
    int stale = made && pwrite(fd, zero, 4, 65536 + 1312) == 4 && pwrite(fd, &c, 1, at[1]) == 1;
    wrong = -1;
    clean = stale && hashes_said(img, "-n", &wrong);
    ok("ufs2: without the flag, stale hashes are not faults", clean && wrong == 0);
    if (fd >= 0)
        close(fd);
    unlink(img);
}

/* What newfs leaves in the root, told only where it is there.  On a UFS1 volume
 * the other tells of the NetBSD and OpenBSD flavours leave several systems, so
 * the verdict moves with these; on UFS2 the tell is looked for by name. */
static int findfs_says(const char *img, const char *what) {
    char out[4096];
    const char *const argv[] = { "./findfs.filsys", "-V", img, NULL };
    return run_argv(argv, out, sizeof out) == 0 && strstr(out, what) != NULL;
}

/* A Solaris log in a volume of byte order `bo`: four blocks taken from a
 * file, which keeps none of them, the first holding the extents that name the
 * other three, and fs_logbno naming the first.  fs_logbno lies where 4.4BSD
 * has fs_inodefmt, so the volume is restated in Solaris's 4.2BSD form: the
 * root's names lose their types.  Returns 0 if it could not be laid out. */
static int solaris_log(const char *img, const byte_order_ops_t *bo) {
    uint8_t *sb = malloc(2048), *b = NULL, ino_raw[128];
    filsys_t *fs = NULL;
    uint32_t ino = 0;
    int fd = open(img, O_RDWR);
    int made = sb && fd >= 0 && pread(fd, sb, 2048, 8192) == 2048;
    uint32_t bsize = made ? bo->get32(sb + 48) : 0, fsize = made ? bo->get32(sb + 52) : 0;
    uint32_t shift = made ? bo->get32(sb + 100) : 0;
    made = made && bsize && fsize && shift < 8 && (b = calloc(1, bsize)) != NULL &&
           filsys_open(&fs, FILSYS_UFS1, img, 0, 0, 0, 0, NULL) == 0 &&
           filsys_create(fs, "/log", 0100600, 0, 0, &ino) == 0;
    for (uint32_t i = 0; made && i < 4; i++)
        made = filsys_write(fs, "/log", b, bsize, (off_t)i * bsize) == (ssize_t)bsize;
    if (fs)
        filsys_close(fs);
    off_t itab = made ? (off_t)bo->get32(sb + 16) * fsize : 0;
    uint8_t w[4] = {0};
    made = made && pread(fd, w, 4, itab + 2 * 128 + 40) == 4;
    off_t dir = made ? (off_t)bo->get32(w) * fsize : 0;
    made = made && pread(fd, b, 512, dir) == 512;
    for (size_t e = 0, len = 0; made && e + 8 < 512; e += len) {
        uint8_t namlen = b[e + 7];             /* after d_type */
        b[e + 6] = bo == &bo_le ? namlen : 0;  /* a 16-bit d_namlen */
        b[e + 7] = bo == &bo_le ? 0 : namlen;
        len = bo->get16(b + e + 4);
        made = len >= 8;
    }
    uint8_t none[4] = {0};
    made = made && pwrite(fd, b, 512, dir) == 512 &&
           pwrite(fd, none, 4, 8192 + 1320) == 4;   /* fs_maxsymlinklen */
    if (made)
        memset(b, 0, bsize);
    off_t at = itab + (off_t)ino * 128;
    made = made && pread(fd, ino_raw, 128, at) == 128;
    if (made) {
        uint32_t db[4];
        for (int i = 0; i < 4; i++)
            db[i] = bo->get32(ino_raw + 40 + 4 * i);
        memset(ino_raw + 8, 0, 8);             /* di_size */
        memset(ino_raw + 40, 0, 16);           /* di_db */
        memset(ino_raw + 104, 0, 4);           /* di_blocks */
        bo->put32(b + 8, 3);                   /* type 0, three extents */
        bo->put32(b + 12, 3 * bsize);
        for (uint32_t i = 0; i < 3; i++) {
            bo->put32(b + 20 + 12 * i, i * (bsize / 512));
            bo->put32(b + 24 + 12 * i, db[i + 1] << shift);
            bo->put32(b + 28 + 12 * i, bsize / 512);
        }
        uint32_t sum = 0;
        for (uint32_t i = 0; i < bsize; i += 4)
            sum += bo->get32(b + i);
        bo->put32(b + 4, sum);
        uint8_t l[4];
        bo->put32(l, db[0] << shift);
        made = pwrite(fd, ino_raw, 128, at) == 128 &&
               pwrite(fd, b, bsize, (off_t)db[0] * fsize) == (ssize_t)bsize &&
               pwrite(fd, l, 4, 8192 + 1324) == 4;
    }
    if (fd >= 0)
        close(fd);
    free(b);
    free(sb);
    return made;
}

/* What `fsck.filsys -n` says of a Solaris volume, which no other run opens. */
static int solaris_check_says(const char *img, const char *what) {
    char cmd[256];
    snprintf(cmd, sizeof cmd, "./fsck.filsys -n -v ufs1 %s", img);
    return strstr(tool_says(cmd), what) != NULL;
}

/* A UFS1 volume with Solaris's fs_state beside fs_time, in either byte order:
 * findfs names it, offers it read-only, and nothing opens it for writing; the
 * check counts its log's blocks as used. */
void test_ufs_solaris(void) {
    const char *img = "test_matrix_solaris.img";
    for (int be = 0; be <= 1; be++) {
        int fd = open(img, O_RDWR | O_CREAT | O_TRUNC, 0666);
        filsys_mkfs_opts_t opts = {0};
        opts.blocks = 70000;
        opts.arch = be ? "sparc" : "x86";
        uint64_t written = 0;
        const char *err = NULL;
        int made = fd >= 0 && ftruncate(fd, (off_t)70000 * 512) == 0 &&
                   filsys_mkfs(FILSYS_UFS1, &filsys_io_file, fd, 0, &opts, &written, &err) == 0;
        /* fs_time at 32; fs_state at 132, or 1336 in the big-endian layout */
        uint8_t t[4], s[4];
        made = made && pread(fd, t, 4, 8192 + 32) == 4;
        const byte_order_ops_t *bo = be ? &bo_be : &bo_le;
        if (made) {
            bo->put32(s, 0x7c269d38u - bo->get32(t));
            made = pwrite(fd, s, 4, 8192 + (be ? 1336 : 132)) == 4;
        }
        if (fd >= 0)
            close(fd);
        filsys_t *fs = NULL;
        int refused = made && filsys_open(&fs, FILSYS_UFS1, img, 0, 0, 0, 0, NULL) != 0;
        if (made && !refused)
            filsys_close(fs);
        fs = NULL;
        int reads = made && filsys_open(&fs, FILSYS_UFS1, img, 1, 0, 0, 0, NULL) == 0;
        if (reads)
            filsys_close(fs);
        char what[96];
        snprintf(what, sizeof what, "Solaris volume (%s): not opened for writing", opts.arch);
        ok(what, refused);
        snprintf(what, sizeof what, "Solaris volume (%s): read", opts.arch);
        ok(what, reads);
        snprintf(what, sizeof what, "Solaris volume (%s): findfs offers it read-only", opts.arch);
        ok(what, made && findfs_says(img, "(Solaris form, read-only)") &&
           findfs_says(img, "-o ro,offset=0"));

        /* fs_time moves when a file is written: the state goes with it */
        uint8_t none[4] = {0};
        fd = made ? open(img, O_RDWR) : -1;
        int logged = fd >= 0 && pwrite(fd, none, 4, 8192 + (be ? 1336 : 132)) == 4 &&
                     solaris_log(img, bo) && pread(fd, t, 4, 8192 + 32) == 4;
        if (logged) {
            bo->put32(s, 0x7c269d38u - bo->get32(t));
            logged = pwrite(fd, s, 4, 8192 + (be ? 1336 : 132)) == 4;
        }
        snprintf(what, sizeof what, "Solaris volume (%s): the log is not missing blocks",
                 opts.arch);
        ok(what, logged && solaris_check_says(img, "missing=0  dup=0") &&
           solaris_check_says(img, "errors=0"));
        /* without fs_logbno, and with a spoiled checksum, they are */
        uint8_t l[4] = {0}, keep[4];
        logged = logged && pread(fd, keep, 4, 8192 + 1324) == 4 &&
                 pwrite(fd, l, 4, 8192 + 1324) == 4;
        snprintf(what, sizeof what, "Solaris volume (%s): unnamed, they are missing", opts.arch);
        ok(what, logged && solaris_check_says(img, "missing=32  dup=0"));
        off_t head = logged ? (off_t)(bo->get32(keep) / 2) * 1024 : 0;
        logged = logged && pwrite(fd, keep, 4, 8192 + 1324) == 4 &&
                 pwrite(fd, "x", 1, head + 100) == 1;
        snprintf(what, sizeof what, "Solaris volume (%s): a damaged extent block is not believed",
                 opts.arch);
        ok(what, logged && solaris_check_says(img, "block of extents is not one") &&
           solaris_check_says(img, "missing=32  dup=0"));
        if (fd >= 0)
            close(fd);
    }
    unlink(img);
}

/* A device node `word` in a new UFS volume of newfs `flavor`, read back as
 * `major` and `minor`.  With `solaris` set the volume is then stamped as
 * Solaris's, which keeps the word in di_db[1] on a little-endian machine. */
static int devnum_reads(const char *flavor, const char *arch, int solaris,
                        uint64_t word, uint32_t major, uint32_t minor) {
    const char *img = "test_matrix_devnum.img";
    /* A new NetBSD UFS1 volume is FreeBSD's too, as far as anything in it
     * tells; a UFS2 one is NetBSD's. */
    /* a word past 32 bits is FreeBSD's UFS2 alone */
    int wide = word > 0xffffffffu;
    int u2 = wide || (!solaris && !strcmp(flavor, "netbsd") && word > 0xffff);
    int edition = u2 ? FILSYS_UFS2 : FILSYS_UFS1;
    const char *mk[] = { "./mkfs.filsys", "-v", u2 ? "ufs2" : "ufs1", "-T", flavor,
                         "-a", arch, img, "8000", NULL };
    char *said = malloc(1024);
    uint8_t *sb = malloc(2048), w[8] = {0};
    const byte_order_ops_t *bo = strcmp(arch, "sparc") ? &bo_le : &bo_be;
    filsys_t *fs = NULL;
    uint32_t ino = 0;
    unlink(img);
    int made = said && sb && run_argv(mk, said, 1024) == 0 &&
               filsys_open(&fs, edition, img, 0, 0, 0, 0, NULL) == 0 &&
               filsys_mknod(fs, "/n", 0020600, word, 0, 0) == 0 &&
               filsys_lookup(fs, "/n", &ino, NULL) == 0;
    if (fs)
        filsys_close(fs);
    int fd = made && solaris ? open(img, O_RDWR) : -1;
    if (made && solaris) {
        made = fd >= 0 && pread(fd, sb, 2048, 8192) == 2048;
        off_t at = made ? (off_t)bo->get32(sb + 16) * bo->get32(sb + 52) +
                          (off_t)ino * 128 + 40 : 0;
        bo->put32(w + (bo == &bo_le ? 4 : 0), (uint32_t)word);
        made = made && pwrite(fd, w, 8, at) == 8;
        bo->put32(w, 0x7c269d38u - bo->get32(sb + 32));
        made = made && pwrite(fd, w, 4, 8192 + (bo == &bo_le ? 132 : 1336)) == 4;
    }
    if (fd >= 0)
        close(fd);
    fs = NULL;
    filsys_stat_t st = {0};
    made = made && filsys_open(&fs, edition, img, 1, 0, 0, 0, NULL) == 0 &&
           filsys_stat_ino(fs, ino, &st) == 0;
    if (fs)
        filsys_close(fs);
    made = made && st.rdev_major == major && st.rdev_minor == minor;
    /* and the other way: the word the library gives for these numbers.  A
     * Solaris volume is never written. */
    uint64_t back = 0;
    uint32_t ino2 = 0;
    filsys_stat_t st2 = {0};
    fs = NULL;
    made = made && (solaris ||
           (filsys_open(&fs, edition, img, 0, 0, 0, 0, NULL) == 0 &&
           filsys_devword(fs, major, minor, &back) == 0 &&
           filsys_mknod(fs, "/m", 0020600, back, 0, 0) == 0 &&
           filsys_lookup(fs, "/m", &ino2, NULL) == 0 &&
           filsys_stat_ino(fs, ino2, &st2) == 0 &&
           st2.rdev_major == major && st2.rdev_minor == minor &&
           (wide || filsys_devword(fs, 0x10000, 0, &back) == -EINVAL)));
    if (fs)
        filsys_close(fs);
    free(said);
    free(sb);
    unlink(img);
    return made;
}

/* Every system takes its device words apart its own way past a byte each. */
void test_devnum(void) {
    static const char *const flavor[] = { "openbsd", "netbsd", "freebsd", "44bsd" };
    for (size_t i = 0; i < sizeof flavor / sizeof flavor[0]; i++) {
        char what[96];
        snprintf(what, sizeof what, "device 3,7 on a %s volume", flavor[i]);
        ok(what, devnum_reads(flavor[i], "x86", 0, 0x0307, 3, 7));
    }
    /* one word, three readings */
    ok("device word 0x00120334, OpenBSD: 3,0x1234",
       devnum_reads("openbsd", "x86", 0, 0x00120334, 3, 0x1234));
    ok("device word 0x00120334, FreeBSD: 3,0x120034",
       devnum_reads("freebsd", "x86", 0, 0x00120334, 3, 0x120034));
    ok("device word 0x00120334, NetBSD: 515,0x134",
       devnum_reads("netbsd", "x86", 0, 0x00120334, 0x203, 0x134));
    ok("device word 0x00001256123434ab, FreeBSD's UFS2: 0x1234,0x123456ab",
       devnum_reads("freebsd", "x86", 0, 0x00001256123434abull, 0x1234, 0x123456ab));
    ok("device word 0x01210334, NetBSD: 259,0x1234",
       devnum_reads("netbsd", "sparc", 0, 0x01210334, 259, 0x1234));
    for (int be = 0; be <= 1; be++) {
        const char *arch = be ? "sparc" : "x86";
        char what[96];
        snprintf(what, sizeof what, "Solaris %s device, SVR3 form: 3,7", arch);
        ok(what, devnum_reads("44bsd", arch, 1, 0x0307, 3, 7));
        snprintf(what, sizeof what, "Solaris %s device, large form: 5,0x1234", arch);
        ok(what, devnum_reads("44bsd", arch, 1, (5u << 18) | 0x1234, 5, 0x1234));
    }
}

void test_ufs_root_tells(void) {
    const char *img = "test_matrix_root.img";
    for (int v = 1; v <= 2; v++) {
        const int id = v == 1 ? FILSYS_UFS1 : FILSYS_UFS2;
        const byte_order_ops_t *bo = filsys_getformat(id).bo;
        for (int gid = 0; gid <= 5; gid += 5) {
            int fd = open(img, O_RDWR | O_CREAT | O_TRUNC, 0666);
            filsys_mkfs_opts_t opts = {0};
            opts.blocks = 70000;
            opts.flavor = FILSYS_FLAVOR_NETBSD;
            uint64_t written = 0;
            const char *err = NULL;
            filsys_t *fs = NULL;
            int made = fd >= 0 && ftruncate(fd, (off_t)70000 * 512) == 0 &&
                       filsys_mkfs(id, &filsys_io_file, fd, 0, &opts, &written, &err) == 0;
            if (made && filsys_open(&fs, id, img, 0, 0, 0, 0, NULL) == 0) {
                made = filsys_mkdir(fs, "/.snap", 0775, 0, gid) == 0;
                filsys_close(fs);
            }
            char what[96];
            snprintf(what, sizeof what, "ufs%d: a .snap directory of group %d %s FreeBSD's",
                     v, gid, gid ? "is" : "is not");
            ok(what, made &&
               findfs_says(img, "a .snap directory of group operator") == (gid == 5) &&
               (v == 2 || !gid || findfs_says(img, "4.4BSD form, FreeBSD")));
            if (fd >= 0)
                close(fd);
        }
        /* the root's times: all gone tells on UFS1 only, and one left does not */
        for (int left = 0; left <= 1; left++) {
            int fd = open(img, O_RDWR | O_CREAT | O_TRUNC, 0666);
            filsys_mkfs_opts_t opts = {0};
            opts.blocks = 70000;
            opts.flavor = FILSYS_FLAVOR_OPENBSD;
            uint64_t written = 0;
            const char *err = NULL;
            uint8_t sb[1536], zero[48] = {0};
            int made = fd >= 0 && ftruncate(fd, (off_t)70000 * 512) == 0 &&
                       filsys_mkfs(id, &filsys_io_file, fd, 0, &opts, &written, &err) == 0 &&
                       pread(fd, sb, sizeof sb, v == 1 ? 8192 : 65536) == (ssize_t)sizeof sb;
            if (made) {
                off_t root = (off_t)bo->get32(sb + 16) * bo->get32(sb + 52) +
                             2 * (v == 1 ? 128 : 256);
                size_t n = v == 1 ? (left ? 16 : 24) : (left ? 16 : 24);
                made = pwrite(fd, zero, n, root + (v == 1 ? 16 : 32)) == (ssize_t)n;
                if (made && v == 2)     /* the nanoseconds and birth time too */
                    made = pwrite(fd, zero, 12, root + 64) == 12;
            }
            char what[96];
            snprintf(what, sizeof what, "ufs%d: a root with %s %s NetBSD's", v,
                     left ? "one time left" : "no times", v == 1 && !left ? "is" : "is not");
            ok(what, made &&
               findfs_says(img, "no times on the root directory") == (v == 1 && !left) &&
               (v == 2 || findfs_says(img, "4.4BSD form, NetBSD") == (!left)));
            if (fd >= 0)
                close(fd);
        }
    }
    unlink(img);
}

/* Every tell of every system, as the table in tools/judge/TELLS lists them:
 * a volume made for a system, and then given one mark of another, is named
 * for the system the most tells agree on, and the tells' disagreement shows. */
void test_ufs_tells(void) {
    static const struct { int ed, flavor, blocks; off_t sbat; } v[] = {
        { FILSYS_UFS1, FILSYS_FLAVOR_44BSD,   8000,  8192 },
        { FILSYS_UFS1, FILSYS_FLAVOR_OPENBSD, 8000,  8192 },
        { FILSYS_UFS1, FILSYS_FLAVOR_NETBSD,  8000,  8192 },
        { FILSYS_UFS1, FILSYS_FLAVOR_FREEBSD, 8000,  8192 },
        { FILSYS_UFS1, FILSYS_FLAVOR_FREEBSD22, 8000, 8192 },
        { FILSYS_UFS1, FILSYS_FLAVOR_FREEBSD45, 8000, 8192 },
        { FILSYS_UFS2, FILSYS_FLAVOR_OPENBSD, 70000, 65536 },
        { FILSYS_UFS2, FILSYS_FLAVOR_NETBSD,  70000, 65536 },
        { FILSYS_UFS2, FILSYS_FLAVOR_FREEBSD, 70000, 65536 },
    };
    for (size_t k = 0; k < sizeof v / sizeof v[0]; k++) {
        const char *img = "test_matrix_tells.img";
        int fd = open(img, O_RDWR | O_CREAT | O_TRUNC, 0666);
        filsys_mkfs_opts_t opts = {0};
        opts.blocks = (uint64_t)v[k].blocks;
        opts.flavor = v[k].flavor;
        uint64_t written = 0;
        const char *err = NULL;
        int made = fd >= 0 && ftruncate(fd, (off_t)v[k].blocks * 512) == 0 &&
                   filsys_mkfs(v[k].ed, &filsys_io_file, fd, 0, &opts, &written, &err) == 0;
        const byte_order_ops_t *bo = filsys_getformat(v[k].ed).bo;
        char what[128], cmd[160];
        const char *out = "";
        snprintf(cmd, sizeof cmd, "./findfs.filsys -V %s", img);
        if (made)
            out = tool_says(cmd);
        /* NetBSD's UFS1 newfs leaves nothing FreeBSD's could not have: the parent */
        const char *name = ffs_flavor_name(
            v[k].ed == FILSYS_UFS1 && v[k].flavor == FILSYS_FLAVOR_NETBSD ?
                FILSYS_FLAVOR_FREEBSD : v[k].flavor);
        char want[48];
        snprintf(want, sizeof want, "made by: %s", name);
        snprintf(what, sizeof what, "%s -T %s: the tells say %s",
                 v[k].ed == FILSYS_UFS2 ? "ufs2" : "ufs1", name, name);
        const char *at = strstr(out, want);
        /* the whole name: "FreeBSD" is also how "FreeBSD 4.5" begins */
        ok(what, made && at && (at[strlen(want)] == ':' || !strncmp(at + strlen(want), " (", 2)));
        /* FreeBSD 4.5 mounting a 2.2 volume fills in the directory averages */
        if (made && v[k].flavor == FILSYS_FLAVOR_FREEBSD22) {
            uint8_t a1[4], a2[4];
            bo->put32(a1, 16384);
            bo->put32(a2, 64);
            made = pwrite(fd, a1, 4, v[k].sbat + 1196) == 4 &&
                   pwrite(fd, a2, 4, v[k].sbat + 1200) == 4;
            out = tool_says(cmd);
            ok("ufs1 -T FreeBSD 2.2 with directory averages is FreeBSD 4.5",
               made && strstr(out, "made by: FreeBSD 4.5") != NULL);
            bo->put32(a1, 0);
            made = made && pwrite(fd, a1, 4, v[k].sbat + 1196) == 4 &&
                   pwrite(fd, a1, 4, v[k].sbat + 1200) == 4;
        }
        /* a mark of a system that does not write the others': FreeBSD's mount
         * time on a volume of another, which is then a disagreement of tells */
        if (made && v[k].flavor != FILSYS_FLAVOR_FREEBSD && v[k].ed == FILSYS_UFS1 &&
            v[k].flavor != FILSYS_FLAVOR_44BSD) {
            uint8_t w[4];
            bo->put32(w, 1700000000u);
            made = pwrite(fd, w, 4, v[k].sbat + 1208) == 4;
            out = tool_says(cmd);
            snprintf(what, sizeof what, "ufs1 -T %s with FreeBSD's mount time: tells disagree",
                     name);
            ok(what, made && strstr(out, "fs_mtime") != NULL);
        }
        /* mounted by OpenBSD: the marks its kernel adds are FreeBSD's and
         * NetBSD's too, and only its volume has no clusters */
        if (made && v[k].flavor == FILSYS_FLAVOR_OPENBSD && v[k].ed == FILSYS_UFS1) {
            uint8_t w[4], flags = 0x80;
            bo->put32(w, 0);
            made = pwrite(fd, w, 4, v[k].sbat + 1208) == 4;
            made = made && pread(fd, w, 4, v[k].sbat + 48) == 4 &&
                   pwrite(fd, w, 4, v[k].sbat + 860) == 4 &&
                   pwrite(fd, &flags, 1, v[k].sbat + 211) == 1;
            out = tool_says(cmd);
            ok("ufs1 mounted by OpenBSD: no clusters says so without doubt",
               made && strstr(out, "made by: OpenBSD:") != NULL);
        }
        if (fd >= 0)
            close(fd);
        unlink(img);
    }
}

/* The cluster length each system's newfs sets, in the default 16K blocks:
 * DragonFly 6.4.2's own root volume carries the freebsd45 pair, 7 and 7. */
void test_ufs_clusters(void) {
    static const struct { int flavor; uint32_t maxcontig, contig; } v[] = {
        { FILSYS_FLAVOR_44BSD, 4, 4 },     { FILSYS_FLAVOR_OPENBSD, 1, 0 },
        { FILSYS_FLAVOR_NETBSD, 4, 4 },    { FILSYS_FLAVOR_FREEBSD, 64, 16 },
        { FILSYS_FLAVOR_FREEBSD22, 3, 3 }, { FILSYS_FLAVOR_FREEBSD45, 7, 7 },
    };
    const byte_order_ops_t *bo = filsys_getformat(FILSYS_UFS1).bo;
    for (size_t k = 0; k < sizeof v / sizeof v[0]; k++) {
        const char *img = "test_matrix_clusters.img";
        int fd = open(img, O_RDWR | O_CREAT | O_TRUNC, 0666);
        filsys_mkfs_opts_t opts = {0};
        opts.blocks = 40000;
        opts.flavor = v[k].flavor;
        opts.bsize = 16384;
        uint64_t written = 0;
        const char *err = NULL;
        int made = fd >= 0 && ftruncate(fd, (off_t)40000 * 512) == 0 &&
                   filsys_mkfs(FILSYS_UFS1, &filsys_io_file, fd, 0, &opts, &written, &err) == 0;
        uint8_t a[4], b[4], where[4], fsz[4], n[4];
        made = made && pread(fd, a, 4, 8192 + 88) == 4 && pread(fd, b, 4, 8192 + 1316) == 4 &&
               pread(fd, where, 4, 8192 + 12) == 4 && pread(fd, fsz, 4, 8192 + 52) == 4 &&
               pread(fd, n, 4, (off_t)bo->get32(where) * bo->get32(fsz) + 112) == 4;
        char what[128];
        snprintf(what, sizeof what, "ufs1 %s: cluster length %u, summary %u",
                 ffs_flavor_name(v[k].flavor), v[k].maxcontig, v[k].contig);
        ok(what, made && bo->get32(a) == v[k].maxcontig && bo->get32(b) == v[k].contig &&
                 (bo->get32(n) != 0) == (v[k].contig != 0));
        char out[4096];
        const char *const argv[] = { "./findfs.filsys", "-V", img, NULL };
        const char *line = made && run_argv(argv, out, sizeof out) == 0
                           ? strstr(out, "made by: ") : NULL;
        const char *end = line ? strchr(line, 10) : NULL;
        snprintf(what, sizeof what, "ufs1 %s: the tells are printed whole",
                 ffs_flavor_name(v[k].flavor));
        ok(what, end && end[-1] == 0x5d);
        if (fd >= 0)
            close(fd);
        unlink(img);
    }
}

/* The groups mkfs gives a volume are its system's newfs's.  The figures are from volumes the systems' own newfs made (64 MB, 8K blocks:
 * NetBSD 11's 3968 inodes a group where OpenBSD's form has 4096). */
void test_ufs_group_layout(void) {
    static const struct { int ufs2, rule; uint32_t bsize, total, iblkno, contig, fpg, ipg, ncg; } v[] = {
        { 0, FFS_BY_NETBSD, 8192, 65536, 24, 8, 16384, 3968, 4 },
        { 1, FFS_BY_NETBSD, 8192, 65536, 88, 8, 16384, 3872, 4 },
    };
    for (size_t k = 0; k < sizeof v / sizeof v[0]; k++) {
        ffs_shape sh = { v[k].bsize, v[k].bsize / 8, 8, v[k].iblkno, v[k].contig,
                         v[k].ufs2 ? 256u : 128u, v[k].ufs2 };
        ffs_groups g;
        char what[96];
        snprintf(what, sizeof what, "ufs%d: NetBSD's groups for %u fragments",
                 v[k].ufs2 + 1, (unsigned)v[k].total);
        ok(what, ffs_group_layout(&sh, v[k].total, v[k].rule, &g) == 0 &&
                 g.fpg == v[k].fpg && g.ipg == v[k].ipg && g.ncg == v[k].ncg);
        sh.fsize = 0;
        ok("a shape that is absurd is refused",
           ffs_group_layout(&sh, v[k].total, v[k].rule, &g) != 0);
    }
}

/* What the walk of the tree finds: directories made on a FreeBSD volume keep
 * their depth, and no other system's do. */
void test_ufs_walk(void) {
    const char *img = "test_matrix_walk.img";
    for (int v = 1; v <= 2; v++) {
        const int id = v == 1 ? FILSYS_UFS1 : FILSYS_UFS2;
        for (int fb = 0; fb <= 1; fb++) {
            int fd = open(img, O_RDWR | O_CREAT | O_TRUNC, 0666);
            filsys_mkfs_opts_t opts = {0};
            opts.blocks = 70000;
            opts.flavor = fb ? FILSYS_FLAVOR_FREEBSD : FILSYS_FLAVOR_OPENBSD;
            uint64_t written = 0;
            const char *err = NULL;
            filsys_t *fs = NULL;
            int made = fd >= 0 && ftruncate(fd, (off_t)70000 * 512) == 0 &&
                       filsys_mkfs(id, &filsys_io_file, fd, 0, &opts, &written, &err) == 0;
            if (made && filsys_open(&fs, id, img, 0, 0, 0, 0, NULL) == 0) {
                made = filsys_mkdir(fs, "/a", 0755, 0, 0) == 0 &&
                       filsys_mkdir(fs, "/a/b", 0755, 0, 0) == 0;
                filsys_close(fs);
            }
            char what[96];
            snprintf(what, sizeof what, "ufs%d %s: the walk %s directory depths", v,
                     fb ? "FreeBSD" : "OpenBSD", fb ? "finds" : "finds no");
            ok(what, made && findfs_says(img, "directory depths") == fb);
            if (fd >= 0)
                close(fd);
        }
    }
    unlink(img);
}

/* Inode generation numbers: FreeBSD's and OpenBSD's newfs use all 32 bits,
 * NetBSD's never the top one. */
void test_ufs_generations(void) {
    const char *img = "test_matrix_gens.img", *cmd = "./findfs.filsys -V test_matrix_gens.img 2>&1";
    int fd = open(img, O_RDWR | O_CREAT | O_TRUNC, 0666);
    filsys_mkfs_opts_t opts = {0};
    opts.blocks = 8000;
    opts.flavor = FILSYS_FLAVOR_NETBSD;
    uint64_t written = 0;
    const char *err = NULL;
    int made = fd >= 0 && ftruncate(fd, (off_t)8000 * 512) == 0 &&
               filsys_mkfs(FILSYS_UFS1, &filsys_io_file, fd, 0, &opts, &written, &err) == 0;
    const byte_order_ops_t *bo = filsys_getformat(FILSYS_UFS1).bo;
    uint8_t w[4], g[4];
    off_t tab = 0;
    if (made && pread(fd, w, 4, 8192 + 16) == 4 && pread(fd, g, 4, 8192 + 52) == 4)
        tab = (off_t)bo->get32(w) * bo->get32(g);
    for (int i = 3; made && i < 120; i++) {      /* spare inodes, as newfs leaves them */
        bo->put32(g, (uint32_t)i * 1234567u);
        made = tab && pwrite(fd, g, 4, tab + i * 128 + 108) == 4;
    }
    for (int high = 0; high < 3; high++) {
        const char *out = "";
        if (high) {
            /* first one whose top bit is set in one byte order only */
            bo->put32(g, high == 1 ? 0x9e000012u : 0x9e3779b9u);
            made = made && pwrite(fd, g, 4, tab + 5 * 128 + 108) == 4;
        }
        if (made)
            out = tool_says(cmd);
        ok(high == 2 ? "ufs1: a generation number of 32 bits is not NetBSD's"
           : high ? "ufs1: a number swapped by newfs -B is still NetBSD's"
                  : "ufs1: many low generation numbers say NetBSD without doubt",
           made && strstr(out, high == 2 ? "made by: FreeBSD" : "made by: NetBSD:") != NULL);
    }
    if (fd >= 0)
        close(fd);
    unlink(img);
}

/* The byte where UFS2 keeps inode `ino` of the volume open at `fd`, or 0. */
static off_t ufs2_inode_at(int fd, const byte_order_ops_t *bo, uint32_t ino) {
    uint8_t sb[1536];
    if (pread(fd, sb, sizeof sb, 65536) != (ssize_t)sizeof sb)
        return 0;
    uint32_t ipg = bo->get32(sb + 184), fpg = bo->get32(sb + 188);
    uint32_t inopb = bo->get32(sb + 120), frag = bo->get32(sb + 56);
    off_t fsba = (off_t)(ino / ipg) * fpg + bo->get32(sb + 16) +
                 (off_t)((ino % ipg) / inopb) * frag;
    return fsba * bo->get32(sb + 52) + (off_t)(ino % inopb) * 256;
}

/* Does inode `ino` still name `blk` for its attributes, `blk` still hold what
 * was put there, and the volume check clean? */
static int attrs_kept(const char *img, uint32_t ino, const uint8_t *blk, uint32_t n) {
    const byte_order_ops_t *bo = filsys_getformat(FILSYS_UFS2).bo;
    static uint8_t now[65536];
    uint8_t di[256], w[8];
    int fd = open(img, O_RDONLY);
    off_t at = fd >= 0 ? ufs2_inode_at(fd, bo, ino) : 0;
    int good = at && pread(fd, di, sizeof di, at) == (ssize_t)sizeof di &&
               bo->get32(di + 92) == n && pread(fd, w, 4, 65536 + 52) == 4;
    if (good) {
        uint32_t lo = bo->get32(di + 96), hi = bo->get32(di + 100);
        uint64_t b = bo == &bo_le ? (uint64_t)hi << 32 | lo : (uint64_t)lo << 32 | hi;
        good = b && pread(fd, now, n, (off_t)(b * bo->get32(w))) == (ssize_t)n &&
               !memcmp(now, blk, n);
    }
    if (fd >= 0)
        close(fd);
    filsys_t *fs = NULL;
    good = good && filsys_open(&fs, FILSYS_UFS2, img, 0, 0, 1, 0, NULL) == 0 &&
           filsys_check(fs) == 0;
    if (fs)
        filsys_close(fs);
    return good;
}

/* UFS2 keeps a file's extended attributes in blocks of their own.  filsys does
 * not show them; it keeps them through changes to the file, counts them, and
 * frees them with it.  The attributes here are a block that another file
 * wrote, moved over to di_extb by hand. */
void test_ufs2_extattr_blocks(void) {
    const char *img = "test_matrix_ext.img";
    const byte_order_ops_t *bo = filsys_getformat(FILSYS_UFS2).bo;
    static uint8_t blk[65536];
    for (size_t i = 0; i < sizeof blk; i++)
        blk[i] = (uint8_t)(i * 31 + 7);
    int fd = survey_image(img, FILSYS_UFS2, 70000, FILSYS_FLAVOR_NETBSD);
    uint8_t w[4];
    uint32_t bsize = fd >= 0 && pread(fd, w, 4, 65536 + 48) == 4 ? bo->get32(w) : 0;
    filsys_t *fs = NULL;
    filsys_statfs_t before = {0}, after = {0};
    uint32_t f = 0, x = 0;
    int good = bsize && bsize <= sizeof blk &&
               filsys_open(&fs, FILSYS_UFS2, img, 0, 0, 0, 0, NULL) == 0 &&
               filsys_statfs(fs, &before) == 0 &&
               filsys_create(fs, "/f", 0644, 0, 0, &f) == 0 &&
               filsys_create(fs, "/x", 0644, 0, 0, &x) == 0 &&
               filsys_write_ino(fs, x, blk, bsize, 0) == (ssize_t)bsize;
    if (fs)
        filsys_close(fs);
    fs = NULL;
    uint8_t di[256], dx[256];
    off_t at = good ? ufs2_inode_at(fd, bo, f) : 0;
    off_t xat = good ? ufs2_inode_at(fd, bo, x) : 0;
    good = good && pread(fd, di, sizeof di, at) == (ssize_t)sizeof di &&
           pread(fd, dx, sizeof dx, xat) == (ssize_t)sizeof dx;
    if (good) {
        bo->put32(di + 92, bsize);
        memcpy(di + 96, dx + 112, 8);       /* di_extb[0] = x's di_db[0] */
        memcpy(di + 24, dx + 24, 8);        /* and x's count of sectors */
        memset(dx + 16, 0, 16);             /* x is left empty */
        memset(dx + 112, 0, 8);
        good = pwrite(fd, di, sizeof di, at) == (ssize_t)sizeof di &&
               pwrite(fd, dx, sizeof dx, xat) == (ssize_t)sizeof dx;
    }
    ok("ufs2 attributes: a volume with a file's attribute block checks clean",
       good && attrs_kept(img, f, blk, bsize));
    good = good && filsys_open(&fs, FILSYS_UFS2, img, 0, 0, 0, 0, NULL) == 0 &&
           filsys_write_ino(fs, f, blk, sizeof blk, 0) == (ssize_t)sizeof blk;
    if (fs)
        filsys_close(fs);
    fs = NULL;
    ok("ufs2 attributes: kept through a write", good && attrs_kept(img, f, blk, bsize));
    good = good && filsys_open(&fs, FILSYS_UFS2, img, 0, 0, 0, 0, NULL) == 0 &&
           filsys_truncate(fs, "/f", 0) == 0 && filsys_rename(fs, "/f", "/g", 0, 0) == 0;
    if (fs)
        filsys_close(fs);
    fs = NULL;
    ok("ufs2 attributes: kept through a truncate and a rename",
       good && attrs_kept(img, f, blk, bsize));
    good = good && filsys_open(&fs, FILSYS_UFS2, img, 0, 0, 0, 0, NULL) == 0 &&
           filsys_unlink(fs, "/g", 0) == 0 && filsys_unlink(fs, "/x", 0) == 0 &&
           filsys_statfs(fs, &after) == 0 && filsys_check(fs) == 0;
    if (fs)
        filsys_close(fs);
    ok("ufs2 attributes: freed with their file", good && after.bfree == before.bfree);
    if (fd >= 0)
        close(fd);
    unlink(img);
}

/* Put `sec`.`nsec` on the mtime of a new file and read it back from the disk. */
static void stamp_case(int ed, int flavor, const char *n, const char *what,
                       int64_t sec, uint32_t nsec, int64_t want_sec, uint32_t want_nsec) {
    const char *img = "test_matrix_stamp.img";
    int fd = survey_image(img, ed, 70000, flavor);
    filsys_t *fs = NULL;
    uint32_t ino = 0;
    const int64_t s[2] = { sec, sec };
    const uint32_t ns[2] = { nsec, nsec };
    filsys_stat_t st;
    memset(&st, 0, sizeof st);
    int bad = fd < 0 || filsys_open(&fs, ed, img, 0, 0, 0, 0, NULL) != 0 ||
              filsys_create(fs, "/f", 0644, 0, 0, &ino) != 0 ||
              filsys_utimens_nsec_ino(fs, ino, s, ns) != 0;
    if (fs)
        filsys_close(fs);
    fs = NULL;
    bad = bad || filsys_open(&fs, ed, img, 0, 0, 0, 0, NULL) != 0 ||
          filsys_stat_ino(fs, ino, &st) != 0;
    if (fs)
        filsys_close(fs);
    if (fd >= 0)
        close(fd);
    unlink(img);
    char label[128];
    snprintf(label, sizeof label, "%s stamps: %s", n, what);
    ok(label, !bad && st.mtime == want_sec && st.mtime_nsec == want_nsec &&
       (ed == FILSYS_UFS2 ? st.birthtime != 0 : st.birthtime == 0));
}

void test_stamp_ranges(void) {
    const int64_t late = 5000000000ll;          /* past 2106 */
    const int u2 = FILSYS_UFS2, u1 = FILSYS_UFS1, v7 = FILSYS_V7;
    const int none = FILSYS_FLAVOR_NONE;
    const int nb = FILSYS_FLAVOR_OPENBSD, fb = FILSYS_FLAVOR_FREEBSD;
    stamp_case(u2, none, "ufs2", "nanoseconds", 1234567, 987654321, 1234567, 987654321);
    stamp_case(u2, none, "ufs2", "before 1970", -100000, 5, -100000, 5);
    stamp_case(u2, none, "ufs2", "a second before 1970", -1, 0, -1, 0);
    stamp_case(u2, none, "ufs2", "past 2106", late, 0, late, 0);
    stamp_case(u1, nb, "ufs1 openbsd", "nanoseconds", 1234567, 987654321, 1234567, 987654321);
    stamp_case(u1, nb, "ufs1 openbsd", "before 1970", -100000, 5, -100000, 5);
    stamp_case(u1, nb, "ufs1 openbsd", "past 2038 stops there", late, 0, INT32_MAX, 0);
    stamp_case(u1, fb, "ufs1 freebsd", "past 2038", 3000000000ll, 7, 3000000000ll, 7);
    stamp_case(u1, fb, "ufs1 freebsd", "before 1970 is 1970", -100000, 0, 0, 0);
    stamp_case(u1, fb, "ufs1 freebsd", "past 2106 stops there", late, 0, 0xffffffffll, 0);
    stamp_case(v7, none, "v7", "no nanoseconds", 1234567, 987654321, 1234567, 0);
    stamp_case(v7, none, "v7", "before 1970 is 1970", -100000, 0, 0, 0);
    stamp_case(v7, none, "v7", "past 2106 stops there", late, 0, 0xffffffffll, 0);
}

/* Is the modify time (which 0) or the change time (which 1) of `ino` still the
 * old one put there? */
static int times_old(filsys_t *fs, uint32_t ino, int which) {
    filsys_stat_t st;
    if (filsys_stat_ino(fs, ino, &st))
        return -1;
    return which ? st.ctime == 1000 : st.mtime == 1000;
}

static int age(filsys_t *fs, uint32_t ino) {
    const int64_t tv[2] = { 1000, 1000 };
    return filsys_utimens_ino(fs, ino, tv);
}

void test_write_times(void) {
    static const int eds[] = { FILSYS_V7, FILSYS_UFS2 };
    for (size_t k = 0; k < sizeof eds / sizeof eds[0]; k++) {
        const char *img = "test_matrix_times.img";
        int fd = survey_image(img, eds[k], 70000, FILSYS_FLAVOR_NONE);
        filsys_t *fs = NULL;
        int bad = fd < 0 || filsys_open(&fs, eds[k], img, 0, 0, 0, 0, NULL) != 0;
        uint32_t ino = 0, d = 0;
        if (!bad) {
            bad |= filsys_mkdir(fs, "/d", 0755, 0, 0) != 0;
            bad |= filsys_create(fs, "/f", 0644, 0, 0, &ino) != 0;
            bad |= filsys_walk(fs, 2, "d", &d) != 0;
        }
        const char *n = eds[k] == FILSYS_V7 ? "v7" : "ufs2";
        char what[96];
        snprintf(what, sizeof what, "%s times: a write moves mtime", n);
        ok(what, !bad && !age(fs, ino) && filsys_write_ino(fs, ino, "abc", 3, 0) == 3 &&
           times_old(fs, ino, 0) == 0);
        snprintf(what, sizeof what, "%s times: a truncate moves mtime", n);
        ok(what, !bad && !age(fs, ino) && !filsys_truncate(fs, "/f", 1) &&
           times_old(fs, ino, 0) == 0);
        snprintf(what, sizeof what, "%s times: a new name moves the directory's", n);
        ok(what, !bad && !age(fs, d) &&
           !filsys_create(fs, "/d/a", 0644, 0, 0, NULL) && times_old(fs, d, 0) == 0);
        snprintf(what, sizeof what, "%s times: a link moves the file's ctime", n);
        ok(what, !bad && !age(fs, ino) && !age(fs, d) && !filsys_link(fs, "/f", "/d/l") &&
           times_old(fs, d, 0) == 0 && times_old(fs, ino, 1) == 0 &&
           times_old(fs, ino, 0) == 1);
        snprintf(what, sizeof what, "%s times: a rename moves both directories'", n);
        ok(what, !bad && !age(fs, 2) && !age(fs, d) &&
           !filsys_rename(fs, "/d/a", "/b", 0, 0) &&
           times_old(fs, d, 0) == 0 && times_old(fs, 2, 0) == 0);
        snprintf(what, sizeof what, "%s times: a removed name moves the directory's", n);
        ok(what, !bad && !age(fs, d) && !filsys_unlink(fs, "/d/l", 0) &&
           times_old(fs, d, 0) == 0);
        if (fs)
            filsys_close(fs);
        if (fd >= 0)
            close(fd);
        unlink(img);
    }
}

/* The generation number a new file gets in a removed file's inode, on a UFS1
 * volume of `flavor` whose inode had `was`; 0 if it could not be done. */
static uint32_t gen_after(int flavor, uint32_t was) {
    const char *img = "test_matrix_gen.img";
    int fd = survey_image(img, FILSYS_UFS1, 8000, flavor);
    const byte_order_ops_t *bo = filsys_getformat(FILSYS_UFS1).bo;
    uint8_t a[4], b[4], w[4] = {0};
    filsys_t *fs = NULL;
    uint32_t ino = 0;
    int made = fd >= 0 && filsys_open(&fs, FILSYS_UFS1, img, 0, 0, 0, 0, NULL) == 0 &&
               filsys_create(fs, "/f", 0644, 0, 0, &ino) == 0;
    if (fs)
        filsys_close(fs);
    made = made && pread(fd, a, 4, 8192 + 16) == 4 && pread(fd, b, 4, 8192 + 52) == 4;
    off_t at = made ? (off_t)bo->get32(a) * bo->get32(b) + (off_t)ino * 128 + 108 : 0;
    bo->put32(w, was);
    made = made && pwrite(fd, w, 4, at) == 4;
    fs = NULL;
    uint32_t again = 0;
    made = made && filsys_open(&fs, FILSYS_UFS1, img, 0, 0, 0, 0, NULL) == 0 &&
           filsys_unlink(fs, "/f", 0) == 0 &&
           filsys_create(fs, "/g", 0644, 0, 0, &again) == 0 && again == ino;
    if (fs)
        filsys_close(fs);
    made = made && pread(fd, w, 4, at) == 4;
    if (fd >= 0)
        close(fd);
    unlink(img);
    return made ? bo->get32(w) : 0;
}

void test_ufs_new_generations(void) {
    ok("generations: the next one counts up", gen_after(FILSYS_FLAVOR_NETBSD, 7) == 8);
    ok("generations: NetBSD's do not reach the top bit",
       gen_after(FILSYS_FLAVOR_NETBSD, 0x7fffffffu) == 1);
    ok("generations: OpenBSD's do",
       gen_after(FILSYS_FLAVOR_OPENBSD, 0x7fffffffu) == 0x80000000u);
    /* twice, as one number at random may be any */
    uint32_t one = gen_after(FILSYS_FLAVOR_NETBSD, 0);
    uint32_t two = gen_after(FILSYS_FLAVOR_NETBSD, 0);
    ok("generations: an inode with none gets one of 31 bits, at random where libc can",
       one && two && one < 0x80000000u && two < 0x80000000u &&
       (one != two || (one == 1 && two == 1)));
}

/* FreeBSD keeps each directory's depth below the root in its inode, one more
 * than its parent's, and its fsck asks to start tracking depths when a
 * directory below the root has 0; the other systems have no such field. */
void test_ufs_dirdepth(void) {
    static const struct { int ed, flavor, blocks; off_t sbat; int at, want_ab; } t[] = {
        { FILSYS_UFS1, FILSYS_FLAVOR_FREEBSD, 8000,  8192,  4,   1 },
        { FILSYS_UFS2, FILSYS_FLAVOR_FREEBSD, 70000, 65536, 240, 1 },
        { FILSYS_UFS1, FILSYS_FLAVOR_NETBSD,  8000,  8192,  4,   0 },
        { FILSYS_UFS2, FILSYS_FLAVOR_OPENBSD, 70000, 65536, 240, 0 },
    };
    for (size_t k = 0; k < sizeof t / sizeof t[0]; k++) {
        const char *img = "test_matrix_depth.img";
        int fd = open(img, O_RDWR | O_CREAT | O_TRUNC, 0666);
        filsys_mkfs_opts_t opts = {0};
        opts.blocks = (uint64_t)t[k].blocks;
        opts.flavor = t[k].flavor;
        uint64_t written = 0;
        const char *err = NULL;
        int made = fd >= 0 && ftruncate(fd, (off_t)t[k].blocks * 512) == 0 &&
                   filsys_mkfs(t[k].ed, &filsys_io_file, fd, 0, &opts, &written, &err) == 0;
        filsys_t *fs = NULL;
        uint32_t ia = 0, ib = 0, ic = 0;
        int bad = !made || filsys_open(&fs, t[k].ed, img, 0, 0, 0, 0, NULL) != 0;
        if (!bad) {
            bad |= filsys_mkdir(fs, "/a", 0755, 0, 0) != 0;
            bad |= filsys_mkdir(fs, "/a/b", 0755, 0, 0) != 0;
            bad |= filsys_mkdir(fs, "/c", 0755, 0, 0) != 0;
            bad |= filsys_walk(fs, 2, "a", &ia) != 0;
            bad |= filsys_walk(fs, ia, "b", &ib) != 0;
            bad |= filsys_walk(fs, 2, "c", &ic) != 0;
            /* move b under c: its depth is c's, plus one */
            bad |= filsys_rename(fs, "/a/b", "/c/b", 0, 0) != 0;
            filsys_close(fs);
        }
        const byte_order_ops_t *bo = filsys_getformat(t[k].ed).bo;
        uint8_t sb[1536];
        uint32_t isz = t[k].ed == FILSYS_UFS2 ? 256 : 128;
        int rd = !bad && pread(fd, sb, sizeof sb, t[k].sbat) == (ssize_t)sizeof sb;
        uint32_t depth[3] = { 99, 99, 99 };
        const uint32_t ino[3] = { ia, ib, ic };
        for (int i = 0; rd && i < 3; i++) {
            uint8_t w[4];
            uint32_t ipg = bo->get32(sb + 184), fpg = bo->get32(sb + 188), inopb = bo->get32(sb + 120);
            uint32_t fsize = bo->get32(sb + 52), frag = bo->get32(sb + 56), iblkno = bo->get32(sb + 16);
            off_t fsba = (off_t)(ino[i] / ipg) * fpg + iblkno + (off_t)((ino[i] % ipg) / inopb) * frag;
            off_t at = fsba * fsize + (off_t)(ino[i] % inopb) * isz + t[k].at;
            if (pread(fd, w, 4, at) == 4)
                depth[i] = bo->get32(w);
        }
        char what[128];
        snprintf(what, sizeof what, "%s -T %s: directory depths /a=%u /c=%u moved b=%u",
                 t[k].ed == FILSYS_UFS2 ? "ufs2" : "ufs1", ffs_flavor_name(t[k].flavor),
                 depth[0], depth[2], depth[1]);
        if (!rd)
            printf("# depth test: made=%d bad=%d err=%s\n", made, bad, err ? err : "-");
        ok(what, rd && (t[k].want_ab ? (depth[0] == 1 && depth[2] == 1 && depth[1] == 2)
                                     : (depth[0] == 0 && depth[1] == 0 && depth[2] == 0)));
        if (fd >= 0)
            close(fd);
        unlink(img);
    }
}

/* The old inodes (fs_inodefmt -1, fs_maxsymlinklen 0), which newfs -O 0 makes in OpenBSD to 7.4, NetBSD and
 * DragonFly: findfs names the form 43bsd and the tell is there for every flavour, FreeBSD's too (the tell says
 * which systems can have made it; the volume's other marks then disagree).  A volume with 4.4BSD inodes never
 * says it.  Real volumes of the three systems are judged by tools/judge. */
void test_ufs_43bsd(void) {
    static const int fl[] = { FILSYS_FLAVOR_44BSD, FILSYS_FLAVOR_OPENBSD, FILSYS_FLAVOR_NETBSD,
                              FILSYS_FLAVOR_FREEBSD };
    const byte_order_ops_t *bo = filsys_getformat(FILSYS_UFS1).bo;
    for (size_t k = 0; k < sizeof fl / sizeof fl[0]; k++) {
        const char *img = "test_matrix_ifmt.img";
        int fd = open(img, O_RDWR | O_CREAT | O_TRUNC, 0666);
        filsys_mkfs_opts_t opts = {0};
        opts.blocks = 8000;
        opts.flavor = fl[k];
        uint64_t written = 0;
        const char *err = NULL;
        int made = fd >= 0 && ftruncate(fd, 8000L * 512) == 0 &&
                   filsys_mkfs(FILSYS_UFS1, &filsys_io_file, fd, 0, &opts, &written, &err) == 0;
        char cmd[96], what[128];
        const char *out = "";
        snprintf(cmd, sizeof cmd, "./findfs.filsys -V %s", img);
        if (made)
            out = tool_says(cmd);
        snprintf(what, sizeof what, "ufs1 -T %s: 4.4BSD inodes, no 43bsd", ffs_flavor_name(fl[k]));
        ok(what, made && strstr(out, "43bsd") == NULL);
        uint8_t w[8];
        bo->put32(w, 0);                  /* fs_maxsymlinklen 0 */
        bo->put32(w + 4, 0xffffffffu);    /* fs_inodefmt -1 */
        made = made && pwrite(fd, w, 8, 8192 + 1320) == 8;
        if (made)
            out = tool_says(cmd);
        snprintf(what, sizeof what, "ufs1 -T %s with the old inodes: tell and form 43bsd",
                 ffs_flavor_name(fl[k]));
        ok(what, made && strstr(out, "fs_inodefmt -1 (43bsd)") != NULL &&
                     strstr(out, "(43bsd form") != NULL);
        if (fl[k] != FILSYS_FLAVOR_FREEBSD) {
            char want[48];
            snprintf(want, sizeof want, "43bsd form, %s", fl[k] == FILSYS_FLAVOR_44BSD ? "44bsd"
                                                                                   : ffs_flavor_name(fl[k]));
            snprintf(what, sizeof what, "ufs1 -T %s with the old inodes is still named for it",
                     ffs_flavor_name(fl[k]));
            ok(what, made && strstr(out, want) != NULL);
        } else {
            /* FreeBSD never makes these: its marks and the tell disagree, and the tell's three are not FreeBSD */
            ok("ufs1 -T freebsd with the old inodes: the tells disagree, FreeBSD is not alone",
               made && strstr(out, "the tells disagree") != NULL);
        }
        if (fd >= 0)
            close(fd);
        unlink(img);
    }
}

/* mkfs -T nextstep: NeXT's form, clean to fsck, and a lost group header is
 * rebuilt although NeXT leaves fs_nrpos all ones. */
void test_ufs_next_mkfs(void) {
    const char *img = "test_matrix_next.img";
    int fd = open(img, O_RDWR | O_CREAT | O_TRUNC, 0666);
    filsys_mkfs_opts_t opts = {0};
    opts.blocks = 40000;
    opts.flavor = FILSYS_FLAVOR_NEXTSTEP;
    uint64_t written = 0;
    const char *err = NULL;
    int made = fd >= 0 && ftruncate(fd, 40000L * 512) == 0 &&
               filsys_mkfs(FILSYS_UFS1, &filsys_io_file, fd, 0, &opts, &written, &err) == 0;
    ok("nextstep mkfs: made", made);
    uint8_t sb[1376];
    made = made && pread(fd, sb, sizeof sb, 8192) == sizeof sb;
    ok("nextstep mkfs: big-endian UFS1, fragments of 1024 bytes",
       made && bo_be.get32(sb + 1372) == 0x011954 && bo_be.get32(sb + 48) == 8192 &&
       bo_be.get32(sb + 52) == 1024);
    ok("nextstep mkfs: no inode format, no table format, no flags",
       made && bo_be.get32(sb + 1324) == 0xffffffffu &&
       bo_be.get32(sb + 1356) == 0xffffffffu && bo_be.get32(sb + 1312) == 0);
    char cmd[96], out[1024];
    const char *const check[] = { "./fsck.filsys", "-n", img, NULL };
    ok("nextstep mkfs: fsck clean", made && run_argv(check, out, sizeof out) == 0 &&
       strstr(out, "errors=0") != NULL);
    /* the magic of the first group's header, fs_cblkno fragments in; -f,
     * the volume being marked clean */
    static const uint8_t zero[4];
    made = made && pwrite(fd, zero, sizeof zero,
                          (off_t)bo_be.get32(sb + 12) * 1024 + OCG_MAGIC_OFF) == sizeof zero;
    const char *const repair[] = { "./fsck.filsys", "-y", "-f", img, NULL };
    if (made)
        run_argv(repair, out, sizeof out);
    ok("nextstep mkfs: a lost group header is rebuilt",
       made && run_argv(check, out, sizeof out) == 0 && strstr(out, "errors=0") != NULL);
    snprintf(cmd, sizeof cmd, "./findfs.filsys -V %s", img);
    ok("nextstep mkfs: read as the 4.2BSD form",
       made && strstr(tool_says(cmd), "4.2BSD form") != NULL);
    if (fd >= 0)
        close(fd);
    unlink(img);
}

/* A Unix-domain socket is an inode BSD leaves on the disk: fsck knows it and
 * -y leaves it alone. */
void test_ufs_socket_inode(void) {
    static const int ed[] = { FILSYS_UFS1, FILSYS_UFS2 };
    static const char *const name[] = { "ufs1", "ufs2" };
    for (int k = 0; k < 2; k++) {
        const char *img = "test_matrix_sock.img";
        int fd = open(img, O_RDWR | O_CREAT | O_TRUNC, 0666);
        filsys_mkfs_opts_t opts = {0};
        opts.blocks = 8000;
        uint64_t written = 0;
        const char *err = NULL;
        int made = fd >= 0 && ftruncate(fd, 8000L * 512) == 0 &&
                   filsys_mkfs(ed[k], &filsys_io_file, fd, 0, &opts, &written, &err) == 0;
        filsys_t *fs = NULL;
        uint32_t ino = 0;
        if (made && filsys_open(&fs, ed[k], img, 0, 0, 0, 0, NULL) == 0) {
            made = filsys_create(fs, "/s", 0666, 0, 0, &ino) == 0;
            filsys_close(fs);
        }
        /* the first group\x27s inode table: di_mode leads the inode */
        uint8_t sb[1376], mode[2];
        const byte_order_ops_t *bo = filsys_getformat(ed[k]).bo;
        off_t sbat = ed[k] == FILSYS_UFS2 ? 65536 : 8192;
        made = made && ino && pread(fd, sb, sizeof sb, sbat) == (ssize_t)sizeof sb;
        bo->put16(mode, 0140666);
        made = made && pwrite(fd, mode, sizeof mode,
                              (off_t)bo->get32(sb + 16) * bo->get32(sb + 52) +
                                  (off_t)ino * (ed[k] == FILSYS_UFS2 ? 256 : 128)) ==
                           (ssize_t)sizeof mode;
        char out[1024], what[96];
        const char *const check[] = { "./fsck.filsys", "-y", "-f", img, NULL };
        snprintf(what, sizeof what, "%s: fsck knows a socket and leaves it", name[k]);
        ok(what, made && run_argv(check, out, sizeof out) == 0 &&
           strstr(out, "errors=0") != NULL && strstr(out, "unknown type") == NULL);
        if (fd >= 0)
            close(fd);
        unlink(img);
    }
}

/* Detect and survey `img`; "v7|sysiii" and the UFS systems left. */
static int surveyed(const char *img, int fd, char *editions, size_t n, unsigned *systems) {
    filsys_detect_t d;
    const char *why = NULL;
    off_t size = lseek(fd, 0, SEEK_END);
    if (filsys_detect(&d, fd, 0, (uint64_t)size, FILSYS_UNIX, &why) ||
        filsys_survey(&d, img, 0, FILSYS_SLICE_NONE, NULL))
        return 0;
    filsys_detect_editions(&d, editions, n);
    if (systems)
        *systems = d.systems;
    return 1;
}

/* What a tool given no edition would do with `img`: refuse to write (2), to
 * read as well (3), or neither (0); -1 if nothing is found. */
static int tie_answer(const char *img, int fd, const char **arch) {
    filsys_detect_t d;
    const char *why = NULL;
    off_t size = lseek(fd, 0, SEEK_END);
    if (filsys_detect(&d, fd, 0, (uint64_t)size, FILSYS_UNIX, &why) ||
        filsys_survey(&d, img, 0, FILSYS_SLICE_NONE, NULL))
        return -1;
    if (arch)
        *arch = d.arch;
    return (filsys_refuse_tie(&d, 1, "test", img) ? 2 : 0) |
           (filsys_refuse_tie(&d, 0, "test", img) ? 1 : 0);
}

/* The whole volume decides among the editions a superblock fits, and what
 * cannot be told apart is listed. */
void test_survey(void) {
    const char *img = "test_matrix_survey.img";
    char names[64];
    int fd = survey_image(img, FILSYS_V7, 4000, 0);
    const uint8_t zero[10] = { 0 };     /* no totals, no interleave */
    ok("survey: a V7 volume with nothing to tell it apart is v7 or sysiii",
       fd >= 0 && pwrite(fd, zero, 10, 512 + 418) == 10 && surveyed(img, fd, names, sizeof names, NULL) && !strcmp(names, "v7|sysiii"));
    ok("survey: a v7|sysiii tie is read, not written",
       fd >= 0 && tie_answer(img, fd, NULL) == 2);
    filsys_t *fs = NULL;
    uint32_t ino = 0;
    int made = fd >= 0 && filsys_open(&fs, FILSYS_V7, img, 0, 0, 0, 0, NULL) == 0;
    if (made) {
        made = filsys_create(fs, "/f", 0644, 0, 0, &ino) == 0;
        filsys_close(fs);
    }
    /* di_mode leads the 64-byte inode; the i-list starts at block 2 */
    static const uint8_t fifo[2] = { 0xa4, 0x11 }, mpx[2] = { 0xa4, 0x31 };
    off_t at = 1024 + (off_t)(ino ? ino - 1 : 0) * 64;
    made = made && pwrite(fd, fifo, 2, at) == 2;
    ok("survey: a FIFO rules V7 out",
       made && surveyed(img, fd, names, sizeof names, NULL) && !strcmp(names, "sysiii"));
    const char *arch = NULL;
    ok("survey: System III found on a PDP-11 volume is opened as the PDP-11's",
       made && tie_answer(img, fd, &arch) == 0 && arch && !strcmp(arch, "pdp11"));
    made = made && pwrite(fd, mpx, 2, at) == 2;
    ok("survey: a multiplexed file rules System III out",
       made && surveyed(img, fd, names, sizeof names, NULL) && !strcmp(names, "v7"));
    if (fd >= 0)
        close(fd);

    fd = survey_image(img, FILSYS_V8, 4000, 0);
    ok("survey: V8, V10 and the VAX V9 read alike",
       fd >= 0 && surveyed(img, fd, names, sizeof names, NULL) && !strcmp(names, "v8|v10|v9"));
    ok("survey: and may be written as any of them", fd >= 0 && tie_answer(img, fd, NULL) == 0);
    if (fd >= 0)
        close(fd);

    unsigned systems = 0;
    fd = survey_image(img, FILSYS_UFS1, 8000, FILSYS_FLAVOR_NETBSD);
    ok("survey: a new NetBSD UFS1 volume could be NetBSD's or FreeBSD's",
       fd >= 0 && surveyed(img, fd, names, sizeof names, &systems) &&
       (systems & (1u << FILSYS_FLAVOR_NETBSD)) && (systems & (1u << FILSYS_FLAVOR_FREEBSD)));
    made = fd >= 0 && filsys_open(&fs, FILSYS_UFS1, img, 1, 0, 0, 0, NULL) == 0;
    ok("survey: one of them can be chosen, and no stranger",
       made && filsys_choose_system(fs, "netbsd") == 0 &&
       filsys_choose_system(fs, "plan9") == -EINVAL);
    if (made)
        filsys_close(fs);
    if (fd >= 0)
        close(fd);
    fd = survey_image(img, FILSYS_UFS2, 8000, FILSYS_FLAVOR_NETBSD);
    made = fd >= 0 && filsys_open(&fs, FILSYS_UFS2, img, 1, 0, 0, 0, NULL) == 0;
    ok("survey: a system the format rules out is refused",
       made && filsys_choose_system(fs, "44bsd") == -EPERM);
    if (made)
        filsys_close(fs);
    if (fd >= 0)
        close(fd);
    unlink(img);
}

void test_ufs_last_ncyl(void) {
    static const struct { int flavor; const char *name; uint16_t ncyl; } fl[] = {
        { FILSYS_FLAVOR_44BSD,   "44bsd",   0 },
        { FILSYS_FLAVOR_OPENBSD, "openbsd", 0 },
        { FILSYS_FLAVOR_NETBSD,  "netbsd",  1 },
        { FILSYS_FLAVOR_FREEBSD, "freebsd", 1 },
    };
    /* NetBSD's newfs leaves a UFS1 volume that FreeBSD's could have made, and it
     * works the same for both: it is named for the parent */
    static const char *const shown[] = { "4.4BSD form, 44bsd", "4.4BSD form, OpenBSD",
                                         "4.4BSD form, FreeBSD", "4.4BSD form, FreeBSD" };
    static const char *const shown2[] = { NULL, "64-bit addresses, OpenBSD",
                                          "64-bit addresses, NetBSD", "64-bit addresses, FreeBSD" };
    for (size_t k = 0; k < sizeof fl / sizeof fl[0]; k++) {
        const char *img = "test_matrix_ncyl.img";
        int fd = open(img, O_RDWR | O_CREAT | O_TRUNC, 0666);
        filsys_mkfs_opts_t opts = {0};
        opts.blocks = 8000;
        opts.flavor = fl[k].flavor;
        uint64_t written = 0;
        const char *err = NULL;
        uint8_t sb[1536], cg[32];
        int made = fd >= 0 && ftruncate(fd, 8000L * 512) == 0 &&
                   filsys_mkfs(FILSYS_UFS1, &filsys_io_file, fd, 0, &opts,
                               &written, &err) == 0 &&
                   pread(fd, sb, sizeof sb, 8192) == (ssize_t)sizeof sb;
        const byte_order_ops_t *bo = filsys_getformat(FILSYS_UFS1).bo;
        uint32_t ncg = made ? bo->get32(sb + 44) : 0;
        made = made && ncg > 1 &&
               pread(fd, cg, sizeof cg,
                     ((off_t)(ncg - 1) * bo->get32(sb + 188) + bo->get32(sb + 12)) *
                         bo->get32(sb + 52)) == (ssize_t)sizeof cg;
        char what[96];
        snprintf(what, sizeof what, "ufs1 -T %s: last group's cylinder count is %u",
                 fl[k].name, fl[k].ncyl);
        ok(what, made && bo->get16(cg + 16) == fl[k].ncyl);
        if (made) {
            uint8_t first[32];
            ok("ufs1 other groups' cylinder count is 1",
               pread(fd, first, sizeof first, (off_t)bo->get32(sb + 12) * bo->get32(sb + 52)) ==
                       (ssize_t)sizeof first && bo->get16(first + 16) == 1);
        }
        if (fd >= 0)
            close(fd);
        char cmd[256];
        const char *out = "";
        snprintf(cmd, sizeof cmd, "./findfs.filsys %s 2>&1", img);
        out = tool_says(cmd);
        snprintf(what, sizeof what, "ufs1 -T %s: findfs names it %s", fl[k].name, fl[k].name);
        ok(what, strstr(out, shown[k]) != NULL);
        unlink(img);

        if (!shown2[k])
            continue;
        fd = open(img, O_RDWR | O_CREAT | O_TRUNC, 0666);
        made = fd >= 0 && ftruncate(fd, 70000L * 512) == 0;
        opts.blocks = 70000;
        made = made && filsys_mkfs(FILSYS_UFS2, &filsys_io_file, fd, 0, &opts,
                                   &written, &err) == 0;
        if (fd >= 0)
            close(fd);
        out = tool_says(cmd);
        snprintf(what, sizeof what, "ufs2 -T %s: findfs names it %s", fl[k].name, fl[k].name);
        ok(what, made && strstr(out, shown2[k]) != NULL);
        unlink(img);
    }
}

void test_ufs_full_tail(void) {
    const char *img = "test_matrix_tail.img";
    static uint8_t data[8000], back[8000], big[16384];
    for (size_t i = 0; i < sizeof data; i++)
        data[i] = (uint8_t)(i * 11 + 1);
    filsys_t *fs = NULL;
    uint32_t root, ino[8] = { 0 };
    filsys_inode_t ip;
    unlink(img);
    int made = mkfs_image(FILSYS_UFS1, img, 8000, NULL) == 0 &&
               filsys_open(&fs, FILSYS_UFS1, img, 0, 0, 0, 0, NULL) == 0;
    char path[16];
    for (int i = 0; made && i < 8; i++) {    /* one fragment each */
        snprintf(path, sizeof path, "/s%d", i);
        made = filsys_create(fs, path, 0644, 0, 0, NULL) == 0 &&
               filsys_lookup(fs, path, &ino[i], &ip) == 0 &&
               filsys_write_ino(fs, ino[i], data + i, 700, 0) == 700;
    }
    if (made) {
        made = filsys_create(fs, "/fill", 0644, 0, 0, NULL) == 0 &&
               filsys_lookup(fs, "/fill", &root, &ip) == 0;
        off_t at = 0;
        while (made && filsys_write_ino(fs, root, big, sizeof big, at) > 0)
            at += sizeof big;
    }
    ok("ufs1: full tail: filled", made);
    if (!made) {
        if (fs)
            filsys_close(fs);
        return;
    }
    ok("ufs1: full tail: a whole block more is refused",
       filsys_write_ino(fs, ino[0], data, 8000, 20000) == -ENOSPC);
    /* free the fragments after s0, and grow it into them */
    ok("ufs1: full tail: two neighbours removed",
       filsys_unlink(fs, "/s1", 0) == 0 && filsys_unlink(fs, "/s2", 0) == 0);
    memcpy(back, data, 700);
    ok("ufs1: full tail: an append within the block",
       filsys_write_ino(fs, ino[0], data + 700, 3000, 700) == 3000);
    memset(back, 0, sizeof back);
    ok("ufs1: full tail: the file reads",
       filsys_read_ino(fs, ino[0], back, 3700, 0) == 3700 &&
       !memcmp(back, data, 700) && !memcmp(back + 700, data + 700, 3000));
    ok("ufs1: full tail: the next file keeps its bytes",
       filsys_read_ino(fs, ino[3], back, 700, 0) == 700 && !memcmp(back, data + 3, 700));
    ok("ufs1: full tail: truncated longer",
       filsys_truncate(fs, "/s0", 5000) == 0 &&
       filsys_read_ino(fs, ino[0], back, 5000, 0) == 5000 && back[4999] == 0 &&
       !memcmp(back, data, 700));
    ok("ufs1: full tail: clean", filsys_check(fs) == 0);
    filsys_close(fs);
    unlink(img);
}
