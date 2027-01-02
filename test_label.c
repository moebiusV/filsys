/* test_label.c - test_matrix: disk labels and bad-block remapping.
 *
 * SPDX-License-Identifier: ISC */
#include "test_matrix.h"

/* disklabel.filsys, mkfs -S, fsck with no options, a file written and read
 * back through the slice, and the label intact after it all: one kind of
 * label end to end. */
static void label_e2e(const char *what, const char *img, uint64_t bytes,
                      const char *label_args, const char *mkfs_args,
                      int edition, int slice) {
    char cmd[512], out[4096], name[160], want[32];
    unlink(img);
    int fd = open(img, O_RDWR | O_CREAT | O_TRUNC, 0666);
    int made = fd >= 0 && ftruncate(fd, (off_t)bytes) == 0;
    if (fd >= 0)
        close(fd);
    snprintf(cmd, sizeof cmd, "./disklabel.filsys %s %s 2>&1; echo rc=$?", label_args, img);
    tool_out(cmd, out, sizeof out);
    snprintf(name, sizeof name, "%s: disklabel.filsys writes the label", what);
    ok(name, made && strstr(out, "rc=0") != NULL);

    snprintf(cmd, sizeof cmd, "./mkfs.filsys %s -S %d %s 2>&1; echo rc=$?", mkfs_args, slice, img);
    tool_out(cmd, out, sizeof out);
    snprintf(name, sizeof name, "%s: mkfs -S %d", what, slice);
    ok(name, strstr(out, "rc=0") != NULL);

    snprintf(cmd, sizeof cmd, "./fsck.filsys -n %s 2>&1", img);
    tool_out(cmd, out, sizeof out);
    snprintf(want, sizeof want, "(slice %d)", slice);
    snprintf(name, sizeof name, "%s: fsck with no options finds slice %d, clean", what, slice);
    ok(name, strstr(out, want) && strstr(out, "errors=0"));

    filsys_t *fs = NULL;
    const char *err = NULL;
    int wrote = 0;
    static const char text[] = "through the label\n";
    if (filsys_open_disk(&fs, edition, img, 0, 0, 0, 0, NULL, NULL, 0, NULL,
                         1, &err, slice, NULL) == 0) {
        uint32_t ino = 0;
        wrote = filsys_create(fs, "/f", 0644, 0, 0, &ino) == 0 &&
                filsys_write(fs, "/f", text, sizeof text - 1, 0) == (ssize_t)(sizeof text - 1);
        filsys_close(fs);
    }
    char back[64] = "";
    fs = NULL;
    if (filsys_open_disk(&fs, edition, img, 1, 0, 0, 0, NULL, NULL, 0, NULL,
                         1, &err, slice, NULL) == 0) {
        (void)filsys_read(fs, "/f", back, sizeof back - 1, 0);
        filsys_close(fs);
    }
    snprintf(name, sizeof name, "%s: a file written in slice %d reads back", what, slice);
    ok(name, wrote && !strcmp(back, text));

    snprintf(cmd, sizeof cmd, "./disklabel.filsys %s 2>&1; ./fsck.filsys -n %s 2>&1", img, img);
    tool_out(cmd, out, sizeof out);
    snprintf(name, sizeof name, "%s: the label and the filesystem survive", what);
    ok(name, strstr(out, "disk label") && strstr(out, "errors=0"));
    unlink(img);
}

/* Writes through a slice never land on its label's sectors. */
static void label_protect_test(void) {
    const char *img = "test_matrix_bsdlabel.img";
    int fd = open(img, O_RDWR | O_CREAT | O_TRUNC, 0666);
    filsys_label_t spec;
    memset(&spec, 0, sizeof spec);
    spec.mask = 3;
    spec.start[0] = 0;  spec.size[0] = 100;
    spec.start[1] = 100;
    const char *why = NULL;
    int rc = fd >= 0 && ftruncate(fd, 200 * 512) == 0
             ? filsys_label_write(fd, "bsd211", &spec, &why) : -1;
    ok("bsd211 label written by the library", rc == 0);
    filsys_label_t rd;
    ok("bsd211 label reads back: a 0..100, b 100..200",
       rc == 0 && filsys_label_read(fd, NULL, &rd, &why) == 0 && !strcmp(rd.kind, "bsd211") &&
       rd.mask == 3 && rd.size[0] == 100 && rd.start[1] == 100 && rd.size[1] == 100);
    filsys_edition_t ed;
    memset(&ed, 0, sizeof ed);
    ed.fd = fd;
    ed.io = &filsys_io_file;
    uint8_t z[512] = {0};
    int bound = fd >= 0 && filsys_label_bind(&ed, 0, &why) == 0;
    ok("a write over the label sector is refused",
       bound && ed.io->write(&ed, z, 512, 512) == -EROFS);
    ok("a write beside it lands", bound && ed.io->write(&ed, z, 512, 1024) == 0);
    ok("a write past the slice is refused", bound && ed.io->write(&ed, z, 512, 100 * 512) != 0);
    filsys_io_release(&ed);
    ok("the label survives", filsys_label_read(fd, NULL, &rd, &why) == 0);

    spec.start[1] = 150;  spec.size[1] = 100;
    ok("a slice past the disk is refused before writing",
       filsys_label_write(fd, "mbr", &spec, &why) != 0);
    if (fd >= 0)
        close(fd);
    unlink(img);
}

/* A flat image whose block 0 is a PC boot sector (0xAA55, an entry that
 * looks sane) is still read flat when no slice holds a filesystem. */
static void label_hint_test(void) {
    const char *img = "test_matrix_hint.img";
    static const struct { int type, edition, n; const char *what; } c[] = {
        { 3, FILSYS_V7, 1, "a label's V7 settles a V7 or System III tie" },
        { 4, FILSYS_SYSIII, 1, "a label's System V type settles it for System III" },
        { 7, FILSYS_V7, 2, "a label type the volume does not match is ignored" },
    };
    for (size_t i = 0; i < sizeof c / sizeof c[0]; i++) {
        int fd = open(img, O_RDWR | O_CREAT | O_TRUNC, 0666);
        filsys_label_t spec;
        memset(&spec, 0, sizeof spec);
        spec.mask = 3;
        spec.size[0] = 100;
        spec.start[1] = 100;
        spec.size[1] = 4000;
        spec.type[1] = (uint16_t)c[i].type;
        const char *why = NULL;
        int made = fd >= 0 && ftruncate(fd, 4100 * 512) == 0 &&
                   filsys_label_write(fd, "bsd211", &spec, &why) == 0;
        char cmd[256], out[2048];
        snprintf(cmd, sizeof cmd, "./mkfs.filsys -v v7 -S 1 %s 2>&1", img);
        tool_out(cmd, out, sizeof out);
        const uint8_t zero[10] = { 0 };     /* no totals, no interleave */
        made = made && pwrite(fd, zero, 10, 101 * 512 + 418) == 10;
        filsys_detect_t d;
        memset(&d, 0, sizeof d);
        ok(c[i].what, made && filsys_survey(&d, img, 0, 1, NULL) == 0 &&
                      d.edition == c[i].edition && d.neditions == c[i].n);
        if (fd >= 0)
            close(fd);
        unlink(img);
    }
}

/* A UFS1 volume NetBSD's newfs or FreeBSD's could have made, in an MBR
 * partition of each BSD's type. */
static void label_system_test(void) {
    const char *img = "test_matrix_system.img";
    const unsigned nb = 1u << FILSYS_FLAVOR_NETBSD, fb = 1u << FILSYS_FLAVOR_FREEBSD;
    const struct { int type; unsigned systems; const char *what; } c[] = {
        { 0xa9, nb, "an 0xA9 partition settles a UFS volume for NetBSD" },
        { 0xa5, fb, "an 0xA5 partition settles it for FreeBSD" },
        { 0xa6, nb | fb, "a partition type the volume rules out is ignored" },
    };
    for (size_t i = 0; i < sizeof c / sizeof c[0]; i++) {
        int fd = open(img, O_RDWR | O_CREAT | O_TRUNC, 0666);
        filsys_label_t spec;
        memset(&spec, 0, sizeof spec);
        spec.mask = 1 << 1;
        spec.start[1] = 64;
        spec.size[1] = 16000;
        spec.type[1] = (uint16_t)c[i].type;
        spec.active = -1;
        const char *why = NULL;
        int made = fd >= 0 && ftruncate(fd, 16064 * 512) == 0 &&
                   filsys_label_write(fd, "mbr", &spec, &why) == 0;
        char cmd[256], out[2048];
        snprintf(cmd, sizeof cmd, "./mkfs.filsys -v ufs1 -T netbsd -S 1 %s 2>&1", img);
        tool_out(cmd, out, sizeof out);
        filsys_detect_t d;
        memset(&d, 0, sizeof d);
        ok(c[i].what, made && filsys_survey(&d, img, 0, 1, NULL) == 0 &&
                      d.systems == c[i].systems);
        if (fd >= 0)
            close(fd);
        unlink(img);
    }
}

static void label_flat_fallback_test(void) {
    const char *img = "test_matrix_bootsec.img";
    char cmd[256], out[2048];
    unlink(img);
    snprintf(cmd, sizeof cmd, "./mkfs.filsys -v v7 %s 2000 >/dev/null 2>&1", img);
    tool_out(cmd, out, sizeof out);
    int fd = open(img, O_RDWR);
    uint8_t sec[512] = {0};
    sec[446 + 4] = 0x0b;                 /* a FAT32 entry: 10..19 */
    sec[446 + 8] = 10;
    sec[446 + 12] = 10;
    sec[510] = 0x55;
    sec[511] = 0xaa;
    int put = fd >= 0 && pwrite(fd, sec, 512, 0) == 512;
    if (fd >= 0)
        close(fd);
    snprintf(cmd, sizeof cmd, "./fsck.filsys -n %s 2>&1", img);
    tool_out(cmd, out, sizeof out);
    ok("a boot sector that looks like an MBR: the flat filesystem is still found",
       put && strstr(out, "errors=0") && !strstr(out, "slice"));
    unlink(img);
}

/* mkfs -l and -c: bad blocks go into inode 1, never onto the free list. */
uint32_t scan_bad_a, scan_bad_b, scan_bsize;

/* Bad-sector replacement through a slice: the 2.11BSD DEC STD 144 table
 * and the SVR4 alternates table. */
static void put_sector(int fd, uint32_t sec, const char *tag) {
    uint8_t b[512];
    memset(b, 0, sizeof b);
    snprintf((char *)b, sizeof b, "%s", tag);
    (void)!pwrite(fd, b, sizeof b, (off_t)sec * 512);
}

static int slice_sector_is(const char *img, int slice, uint32_t sec_in_slice,
                           const char *tag) {
    filsys_edition_t e;
    memset(&e, 0, sizeof e);
    e.fd = open(img, O_RDWR);
    e.io = &filsys_io_file;
    const char *why = NULL;
    char b[512] = "";
    int r = e.fd >= 0 && filsys_label_bind(&e, slice, &why) == 0 &&
            e.io->read(&e, b, sizeof b, (off_t)sec_in_slice * 512) == 0 &&
            !strcmp(b, tag);
    if (e.io_state)
        filsys_io_release(&e);
    if (e.fd >= 0)
        close(e.fd);
    return r;
}

static int slice_write_sector(const char *img, int slice, uint32_t sec_in_slice,
                              const char *tag) {
    filsys_edition_t e;
    memset(&e, 0, sizeof e);
    e.fd = open(img, O_RDWR);
    e.io = &filsys_io_file;
    const char *why = NULL;
    uint8_t b[512];
    memset(b, 0, sizeof b);
    snprintf((char *)b, sizeof b, "%s", tag);
    int r = e.fd >= 0 && filsys_label_bind(&e, slice, &why) == 0 &&
            e.io->write(&e, b, sizeof b, (off_t)sec_in_slice * 512) == 0;
    if (e.io_state)
        filsys_io_release(&e);
    if (e.fd >= 0)
        close(e.fd);
    return r;
}

static int sector_is(const char *img, uint32_t sec, const char *tag) {
    int fd = open(img, O_RDONLY);
    char b[512] = "";
    int r = fd >= 0 && pread(fd, b, sizeof b, (off_t)sec * 512) == 512 && !strcmp(b, tag);
    if (fd >= 0)
        close(fd);
    return r;
}

static void label_remap_tests(void) {
    const char *img = "test_matrix_remap.img";
    char cmd[512], out[4096];

    /* 2.11BSD: 10 cylinders of 2 tracks of 16 sectors; the table at 304. */
    unlink(img);
    snprintf(cmd, sizeof cmd, "./disklabel.filsys -t bsd211 -g 10/2/16 -s 0:0:288 %s 2>&1", img);
    tool_out(cmd, out, sizeof out);
    int fd = open(img, O_RDWR);
    uint8_t t[512];
    memset(t, 0, sizeof t);
    /* entries {cyl, trk<<8|sec}: 37 = c1 t0 s5, 83 = c2 t1 s3; then the end */
    t[8] = 1; t[9] = 0; t[10] = 5; t[11] = 0;
    t[12] = 2; t[13] = 0; t[14] = 3; t[15] = 1;
    memset(t + 16, 0xff, 4);
    (void)!pwrite(fd, t, sizeof t, 304 * 512);
    put_sector(fd, 37, "BAD37");
    put_sector(fd, 303, "ALT37");
    put_sector(fd, 83, "BAD83");
    close(fd);
    snprintf(cmd, sizeof cmd, "./disklabel.filsys %s 2>&1", img);
    tool_out(cmd, out, sizeof out);
    ok("bad144: disklabel.filsys prints the replacements",
       strstr(out, "bad sector 37 replaced by 303") && strstr(out, "bad sector 83 replaced by 302"));
    ok("bad144: a bad sector reads from its replacement", slice_sector_is(img, 0, 37, "ALT37"));
    ok("bad144: its neighbour reads in place", slice_sector_is(img, 0, 38, ""));
    ok("bad144: a write to a bad sector lands on its replacement",
       slice_write_sector(img, 0, 83, "NEW83") && sector_is(img, 302, "NEW83") &&
       sector_is(img, 83, "BAD83"));
    {   /* a read across a bad sector is split around it */
        filsys_edition_t e;
        memset(&e, 0, sizeof e);
        e.fd = open(img, O_RDWR);
        e.io = &filsys_io_file;
        const char *why = NULL;
        static char b[3 * 512];
        int r = filsys_label_bind(&e, 0, &why) == 0 &&
                e.io->read(&e, b, sizeof b, 36 * 512) == 0 &&
                !strcmp(b + 512, "ALT37");
        filsys_io_release(&e);
        close(e.fd);
        ok("bad144: a read spanning a bad sector takes it from the replacement", r);
    }
    /* bad144(8) does not sort; the kernel's isbad() would miss 37 here */
    fd = open(img, O_RDWR);
    t[8] = 2; t[9] = 0; t[10] = 3; t[11] = 1;
    t[12] = 1; t[13] = 0; t[14] = 5; t[15] = 0;
    (void)!pwrite(fd, t, sizeof t, 304 * 512);
    put_sector(fd, 302, "ALT37b");
    close(fd);
    ok("bad144: an unsorted table (which isbad() half misses) replaces every entry",
       slice_sector_is(img, 0, 37, "ALT37b"));
    /* zeroes on the last track are no table */
    fd = open(img, O_RDWR);
    memset(t, 0, sizeof t);
    (void)!pwrite(fd, t, sizeof t, 304 * 512);
    close(fd);
    ok("bad144: a zeroed last track is no table", slice_sector_is(img, 0, 37, "BAD37"));

    /* SVR4: 20 cylinders of 2 tracks of 16 sectors; UNIX partition from 16. */
    unlink(img);
    snprintf(cmd, sizeof cmd, "./disklabel.filsys -t vtoc -g 20/2/16 -s 1:64:200 %s 2>&1", img);
    tool_out(cmd, out, sizeof out);
    fd = open(img, O_RDWR);
    uint8_t pd[512];
    (void)!pread(fd, pd, sizeof pd, (16 + 29) * 512);
    uint32_t aptr = 30 * 512;
    pd[92] = aptr & 0xff; pd[93] = aptr >> 8; pd[94] = 0; pd[95] = 0;
    pd[96] = 0x00; pd[97] = 0x08;   /* 2048 bytes */
    (void)!pwrite(fd, pd, sizeof pd, (16 + 29) * 512);
    static uint8_t a[2048];
    memset(a, 0, sizeof a);
    a[0] = 0xef; a[1] = 0xbe; a[2] = 0xad; a[3] = 0xde; a[4] = 2;
    a[8] = 1; a[10] = 2; a[12] = 600 & 0xff; a[13] = 600 >> 8;   /* bad tracks */
    a[16] = 7;                                                    /* track 7 */
    a[1028] = 1; a[1030] = 4; a[1032] = 590 & 0xff; a[1033] = 590 >> 8;
    a[1036] = 100;                                                /* sector 100 */
    (void)!pwrite(fd, a, sizeof a, (16 + 30) * 512);
    put_sector(fd, 100, "BAD100");
    put_sector(fd, 590, "ALT100");
    put_sector(fd, 115, "BAD115");
    put_sector(fd, 603, "ALT115");
    close(fd);
    snprintf(cmd, sizeof cmd, "./disklabel.filsys %s 2>&1", img);
    tool_out(cmd, out, sizeof out);
    ok("vtoc alternates: disklabel.filsys prints them",
       strstr(out, "bad sector 100 replaced by 590") &&
       strstr(out, "bad sectors 112... replaced by 600..."));
    ok("vtoc alternates: a bad sector reads from its alternate",
       slice_sector_is(img, 1, 100 - 64, "ALT100"));
    ok("vtoc alternates: a sector on a bad track reads from the alternate track",
       slice_sector_is(img, 1, 115 - 64, "ALT115"));
    ok("vtoc alternates: slice 0, the whole partition, is not remapped",
       slice_sector_is(img, 0, 100 - 16, "BAD100"));
    unlink(img);
}

/* The kind filsys_label_read finds on img ("" if none). */
static const char *label_kind_of(const char *img, filsys_label_t *t) {
    static filsys_label_t mine;
    if (!t)
        t = &mine;
    int fd = open(img, O_RDONLY);
    const char *why = NULL;
    int rc = fd >= 0 ? filsys_label_read(fd, NULL, t, &why) : -1;
    if (fd >= 0)
        close(fd);
    return rc == 0 && t->kind ? t->kind : "";
}

/* Two files hold the same bytes. */
static int files_same(const char *a, const char *b) {
    FILE *fa = fopen(a, "rb"), *fb = fopen(b, "rb");
    int same = fa && fb;
    while (same) {
        int ca = getc(fa), cb = getc(fb);
        same = ca == cb;
        if (ca == EOF)
            break;
    }
    if (fa)
        fclose(fa);
    if (fb)
        fclose(fb);
    return same;
}

/* Running the command disklabel.filsys prints for img gives img back byte
 * for byte. */
static int label_reprint_same(const char *img) {
    char cmd[1024], out[4096];
    snprintf(cmd, sizeof cmd, "cp %s %s.orig && ./disklabel.filsys %s", img, img, img);
    tool_out(cmd, out, sizeof out);
    last_line(out);
    char *p = strstr(out, "disklabel.filsys -");
    if (!p)
        return 0;
    char *nl = strchr(p, '\n');
    if (nl)
        *nl = '\0';
    snprintf(cmd, sizeof cmd, "./%s >/dev/null 2>&1; echo rc=$?", p);
    tool_out(cmd, out, sizeof out);
    char orig[1024];
    snprintf(orig, sizeof orig, "%s.orig", img);
    int same = strstr(out, "rc=0") && files_same(img, orig);   /* not cmp(1): */
    unlink(orig);                  /* diffutils is not in every distribution's base */
    return same;
}

/* A blank image of `bytes` with the label `args` written on it. */
static int label_blank(const char *img, uint64_t bytes, const char *args) {
    char cmd[512], out[2048];
    unlink(img);
    int fd = open(img, O_RDWR | O_CREAT | O_TRUNC, 0666);
    int made = fd >= 0 && ftruncate(fd, (off_t)bytes) == 0;
    if (fd >= 0)
        close(fd);
    snprintf(cmd, sizeof cmd, "./disklabel.filsys %s %s 2>&1; echo rc=$?", args, img);
    tool_out(cmd, out, sizeof out);
    return made && strstr(out, "rc=0") != NULL;
}

/* The label `args` written over what img already holds. */
static int label_blank_keep(const char *img, const char *args) {
    char cmd[512], out[2048];
    snprintf(cmd, sizeof cmd, "./disklabel.filsys %s %s 2>&1; echo rc=$?", args, img);
    tool_out(cmd, out, sizeof out);
    return strstr(out, "rc=0") != NULL;
}

/* Flip one byte at off: the label's checksum (or CRC) must catch it. */
static int label_corrupt_refused(const char *img, uint64_t off) {
    int fd = open(img, O_RDWR);
    uint8_t b = 0;
    int good = fd >= 0 && pread(fd, &b, 1, (off_t)off) == 1;
    b ^= 0x40;
    good = good && pwrite(fd, &b, 1, (off_t)off) == 1;
    filsys_label_t t;
    const char *why = NULL;
    good = good && filsys_label_read(fd, NULL, &t, &why) == -EINVAL && why;
    if (fd >= 0)
        close(fd);
    return good;
}

/* The Sun SMI label, the Solaris x86 VTOC, the 4.4BSD disklabel bare and in
 * the FreeBSD, OpenBSD and NetBSD MBR partitions, and DragonFly's
 * disklabel64: each written from nothing, found with no kind named, used
 * for a filesystem, written again to the same bytes, and refused when its
 * checksum is wrong. */
/* The kind named by the user overrides autodetection, in the library and
 * in every tool: a FreeBSD disk read as NetBSD's (offsets taken as sectors
 * of the disk) or as its MBR, a kind that is not there refused, "none" the
 * flat image. */
static void label_named_tests(char *cmd, size_t ncmd, char *out, size_t nout) {
    const char *img = "test_matrix_lf_named.img";
    int good = label_blank(img, 8 << 20, "-t freebsd -s 0:100:6000 -s 1:7000:");
    snprintf(cmd, ncmd, "./mkfs.filsys -v v7 -S 0 -L freebsd %s >/dev/null 2>&1; echo rc=$?",
             img);
    tool_out(cmd, out, nout);
    good = good && strstr(out, "rc=0");
    ok("named label: mkfs.filsys -L freebsd -S 0", good);

    filsys_label_t t, f;
    const char *why = NULL;
    int fd = open(img, O_RDONLY);
    int rf = fd >= 0 ? filsys_label_read(fd, "freebsd", &f, &why) : -1;
    int rn = fd >= 0 ? filsys_label_read(fd, "netbsd", &t, &why) : -1;
    ok("named label: a FreeBSD label read as netbsd takes its offsets as the disk's",
       good && rf == 0 && rn == 0 && !strcmp(t.kind, "netbsd") && f.start[0] == 100 &&
       t.start[0] == 100 - f.base && t.base == f.base);
    int rm = fd >= 0 ? filsys_label_read(fd, "mbr", &t, &why) : -1;
    ok("named label: the same disk read as its MBR",
       rm == 0 && !strcmp(t.kind, "mbr") && t.start[1] == f.base && t.type[1] == 0xA5);
    why = NULL;
    int rs = fd >= 0 ? filsys_label_read(fd, "smi", &t, &why) : 0;
    ok("named label: a kind that is not on the disk is refused",
       rs == -ENOENT && why && strstr(why, "no smi disk label"));
    why = NULL;
    int rb = fd >= 0 ? filsys_label_read(fd, "bogus", &t, &why) : 0;
    ok("named label: an unknown kind is refused", rb == -EINVAL && why);
    int sl = FILSYS_SLICE_NONE;
    int rp = fd >= 0 ? filsys_label_pick(fd, "none", FILSYS_UNIX, &sl, &why) : -1;
    int rq = fd >= 0 ? filsys_label_read(fd, "none", &t, &why) : 0;
    ok("named label: none is the flat image, the label ignored",
       rp == 0 && sl == FILSYS_SLICE_NONE && rq == -ENOENT);
    if (fd >= 0)
        close(fd);

    snprintf(cmd, ncmd, "./fsck.filsys -n -L freebsd %s 2>&1; "
             "./fsck.filsys -n -L smi %s 2>&1; echo rc=$?", img, img);
    tool_out(cmd, out, nout);
    ok("named label: fsck.filsys -L reads that kind, and refuses one not there",
       strstr(out, "(slice 0)") && strstr(out, "errors=0") &&
       strstr(out, "no smi disk label") && strstr(out, "rc=1"));
    snprintf(cmd, ncmd, "./findfs.filsys -L freebsd %s 2>&1", img);
    tool_out(cmd, out, nout);
    ok("named label: findfs.filsys -L gives the kind to mount.filsys",
       strstr(out, "-o slice=0,label=freebsd") != NULL);
    snprintf(cmd, ncmd, "./disklabel.filsys -L mbr %s 2>&1", img);
    tool_out(cmd, out, nout);
    ok("named label: disklabel.filsys -L mbr prints the MBR under the label",
       strstr(out, ": mbr disk label") && strstr(out, "-t mbr"));
    unlink(img);
}

/* A sector the 3B2 label's defect map replaces is read and written at its
 * replacement: here the one holding the slice's superblock. */
static void label_3b2_defect_tests(void) {
    const char *img = "test_matrix_b32.img";
    char out[2048];
    int made = label_blank(img, 8 << 20, "-t 3b2 -g 256/2/32 -s 0:128:8000");
    /* The map in sector 4: sector 129 (cylinder 2, head 0, sector 1) is
     * replaced by sector 70 (cylinder 1, head 0, sector 6). */
    uint8_t where[8] = { 0, 0, 0, 4, 0, 0, 2, 0 }, map[512], a[512], b[512];
    static const uint8_t entry[8] = { 0, 2, 0, 1, 0, 1, 0, 6 }, zero[512];
    memset(map, 0xff, sizeof map);
    memcpy(map, entry, sizeof entry);
    int fd = open(img, O_RDWR);
    made = made && fd >= 0 && pwrite(fd, where, 8, 60) == 8 &&
           pwrite(fd, map, sizeof map, 4 * 512) == 512;
    run_fmt(out, sizeof out, "./mkfs.filsys -v v7 -S 0 %s 2>&1 && ./fsck.filsys %s 2>&1; "
            "echo rc=$?", img, img);
    ok("3b2 label: a filesystem over a replaced sector", made && strstr(out, "rc=0"));
    ok("3b2 label: written at the replacement, not at the bad sector",
       made && pread(fd, a, 512, 70 * 512) == 512 && pread(fd, b, 512, 129 * 512) == 512 &&
       memcmp(a, zero, 512) && !memcmp(b, zero, 512));
    run_fmt(out, sizeof out, "./disklabel.filsys %s 2>&1", img);
    ok("3b2 label: the replacement is listed",
       strstr(out, "bad sector 129 replaced by 70") != NULL);
    map[3] = 40;                                  /* no such sector on a track */
    made = made && pwrite(fd, map, sizeof map, 4 * 512) == 512;
    run_fmt(out, sizeof out, "./disklabel.filsys %s 2>&1; echo rc=$?", img);
    ok("3b2 label: an entry outside the geometry is refused",
       made && strstr(out, "does not fit") && strstr(out, "rc=1"));
    if (fd >= 0)
        close(fd);
    unlink(img);
}

static void label_family_tests(void) {
    static const struct {
        const char *kind, *args;
        int slice;
        uint64_t sum;            /* a byte the label's checksum covers */
    } k[] = {
        { "3b2",       "-t 3b2 -g 256/2/32 -s 0:128:8000:2 -s 1:8128::4", 0, 65 * 512 + 12 },
        { "smi",       "-t smi -g 256/2/32 -s 0:4c:4096 -s 1:200c:", 0, 444 },
        { "solaris",   "-t solaris -g 256/2/32 -s 0:200:4096 -s 1:5000:", 0, 33 * 512 + 76 },
        { "bsd",       "-t bsd -s 0:64:8000 -s 1:8064:", 0, 512 + 148 },
        { "freebsd",   "-t freebsd -s 0:100:6000 -s 1:7000:", 1, 64 * 512 + 148 },
        { "openbsd",   "-t openbsd -s 0:128:8000 -s 4:8128:", 4, 64 * 512 + 148 },
        { "netbsd",    "-t netbsd -s 0:128:8000 -s 4:8128:", 0, 64 * 512 + 148 },
        { "dragonfly", "-t dragonfly -s 0:256:8000 -s 1:8256:", 1, 64 * 512 + 712 },
    };
    char what[96], img[96];
    for (size_t i = 0; i < sizeof k / sizeof k[0]; i++) {
        snprintf(what, sizeof what, "%s label", k[i].kind);
        snprintf(img, sizeof img, "test_matrix_lf_%s.img", k[i].kind);
        label_e2e(what, img, 8 << 20, k[i].args, "-v v7", FILSYS_V7, k[i].slice);
        int made = label_blank(img, 8 << 20, k[i].args);
        snprintf(what, sizeof what, "%s label: found with no kind named", k[i].kind);
        ok(what, made && !strcmp(label_kind_of(img, NULL), k[i].kind));
        snprintf(what, sizeof what, "%s label: its printed command writes it again, "
                 "byte for byte", k[i].kind);
        ok(what, made && label_reprint_same(img));
        snprintf(what, sizeof what, "%s label: a damaged one is refused", k[i].kind);
        ok(what, made && label_corrupt_refused(img, k[i].sum));
        unlink(img);
    }

    char cmd[512], out[2048];
    label_named_tests(cmd, sizeof cmd, out, sizeof out);

    /* A slice and the raw partition holding it from the same sector: the
     * filesystem is found once, in the slice. */
    const char *img2 = "test_matrix_lf_raw.img";
    int good = label_blank(img2, 8 << 20, "-t bsd -s 0:16:8000 -s 2:16:16368");
    snprintf(cmd, sizeof cmd, "./mkfs.filsys -v v7 -S 0 %s >/dev/null 2>&1 && "
             "./fsck.filsys -n %s 2>&1", img2, img2);
    tool_out(cmd, out, sizeof out);
    ok("bsd label: a filesystem in a and in the raw c at one start is found in a",
       good && strstr(out, "(slice 0)") && strstr(out, "errors=0"));

    /* A big-endian 4.4BSD label in sector 0 at byte 64, as on the VAX and
     * the Alpha (by hand: no writer makes one new): found, and written
     * again where it lies, in its byte order. */
    good = label_blank(img2, 4 << 20, "-t mbr -s 1:63:100");   /* any bytes in sector 0 */
    int fd = open(img2, O_RDWR);
    uint8_t l[512];
    memset(l, 0, sizeof l);
    bo_put32be(l, 0x82564557u);
    bo_put32be(l + 132, 0x82564557u);
    bo_put32be(l + 40, 512);
    bo_put32be(l + 44, 32);
    bo_put32be(l + 48, 4);
    bo_put32be(l + 52, 64);
    bo_put32be(l + 56, 128);
    bo_put32be(l + 60, 8192);
    bo_put16be(l + 138, 3);
    bo_put32be(l + 148, 4000);          /* a: 4000 at 100 */
    bo_put32be(l + 152, 100);
    l[160] = 7;
    bo_put32be(l + 180, 8192);          /* c: the disk */
    uint16_t x = 0;
    for (int i = 0; i < 148 + 48; i += 2)
        x ^= bo_get16be(l + i);
    bo_put16be(l + 136, x);
    uint8_t zero[512];
    memset(zero, 0, sizeof zero);
    good = good && fd >= 0 && pwrite(fd, zero, 512, 0) == 512 &&
           pwrite(fd, l, 196, 64) == 196;
    if (fd >= 0)
        close(fd);
    filsys_label_t t;
    good = good && !strcmp(label_kind_of(img2, &t), "bsd") && t.big && t.at == 64 &&
           t.mask == 5 && t.start[0] == 100 && t.size[0] == 4000 && t.sects == 32;
    ok("bsd label: big-endian, in sector 0 at byte 64 (VAX, Alpha)", good);
    ok("bsd label: the VAX-placed big-endian label is written again byte for byte",
       good && label_reprint_same(img2));
    unlink(img2);

    /* OpenBSD's 48-bit sizes: p_sizeh is the high 16 bits. */
    good = label_blank(img2, 8 << 20, "-t openbsd -s 0:128:8000");
    fd = open(img2, O_RDWR);
    good = good && fd >= 0 && pread(fd, l, 512, 64 * 512) == 512;
    if (good) {
        bo_put16le(l + 148 + 10, 1);
        bo_put16le(l + 136, 0);
        x = 0;
        for (int i = 0; i < 148 + 16 * bo_get16le(l + 138); i += 2)
            x ^= bo_get16le(l + i);
        bo_put16le(l + 136, x);
        good = pwrite(fd, l, 512, 64 * 512) == 512;
    }
    if (fd >= 0)
        close(fd);
    good = good && !strcmp(label_kind_of(img2, &t), "openbsd") &&
           t.size[0] == (1ull << 32) + 8000;
    ok("openbsd label: a 48-bit partition size", good);
    unlink(img2);

    /* A new label goes into the MBR partition of its kind already on the
     * disk, and the disk's other entries stay (OpenBSD's miniroot: an EFI
     * partition at 64, the OpenBSD one at 1024, the label zeroed). */
    good = label_blank(img2, 8 << 20, "-t mbr -s 1:64:960:0xEF -s 4:1024::0xA6");
    good = good && label_blank_keep(img2, "-t openbsd -s 0:1024:8000");
    good = good && !strcmp(label_kind_of(img2, &t), "openbsd") && t.base == 1024;
    fd = open(img2, O_RDONLY);
    good = good && fd >= 0 && pread(fd, l, 512, 0) == 512 && l[446 + 4] == 0xEF &&
           bo_get32le(l + 446 + 8) == 64 && l[446 + 48 + 4] == 0xA6;
    if (fd >= 0)
        close(fd);
    ok("openbsd label: written into the disk's 0xA6 partition, the EFI entry kept", good);
    unlink(img2);

    /* MBR id 0x82 is Linux swap as well as old Solaris: without a sane
     * VTOC in it, the disk is a plain MBR. */
    good = label_blank(img2, 4 << 20, "-t mbr -s 1:63:2000:0x82");
    ok("mbr id 0x82 with no VTOC is a plain MBR, not Solaris",
       good && !strcmp(label_kind_of(img2, NULL), "mbr"));
    unlink(img2);

    /* Real disks, when FILSYS_LABEL_IMAGES names a directory holding them
     * (prebsd's images/, fetched by `prebsd -f disk-labels`): each label is
     * found with no kind named, its slice a holds a UFS superblock where the
     * label says, and its printed command writes it again byte for byte (on
     * a copy).  NetBSD's i386 floppy has no label (a 0x82564557 in its boot
     * code, without d_magic2). */
    const char *dir = getenv("FILSYS_LABEL_IMAGES");
    if (!dir)
        return;
    static const struct {
        const char *file, *kind;
        uint64_t a, sb;          /* slice a's sector; the superblock's byte in it */
        uint32_t magic;
    } r[] = {
        { "label-openbsd77-amd64.img", "openbsd", 1024, 8192 + 1372, 0x011954 },
        { "label-openbsd77-i386.img", "bsd", 0, 8192 + 1372, 0x011954 },
        { "label-openbsd77-sparc64.img", "smi", 0, 8192 + 1372, 0x54190100 },
        { "label-netbsd111-sparc.img", "smi", 0, 8192 + 1372, 0x54190100 },
        { "label-netbsd111-amd64.img", "netbsd", 2048, 8192 + 1372, 0x19012038 },
        { "label-freebsd145-i386.img", "freebsd", 17, 65536 + 1372, 0x19540119 },
        { "label-dragonfly642.img", "dragonfly", 260096, 8192 + 1372, 0x011954 },
        { "label-netbsd111-i386.img", NULL, 0, 0, 0 },
    };
    for (size_t i = 0; i < sizeof r / sizeof r[0]; i++) {
        char path[1024], copy[] = "test_matrix_lf_real.img";
        snprintf(path, sizeof path, "%s/%s", dir, r[i].file);
        if (access(path, R_OK)) {
            snprintf(what, sizeof what, "real %s", r[i].file);
            skip(what, "the image is not in the label directory");
            continue;
        }
        if (!r[i].kind) {
            snprintf(what, sizeof what, "real %s: no label", r[i].file);
            fd = open(path, O_RDONLY);
            ok(what, fd >= 0 && filsys_label_read(fd, NULL, &t, NULL) == -ENOENT);
            if (fd >= 0)
                close(fd);
            continue;
        }
        snprintf(what, sizeof what, "real %s: the %s label, slice a's superblock", r[i].file,
                 r[i].kind);
        uint8_t m[4];
        fd = open(path, O_RDONLY);
        good = !strcmp(label_kind_of(path, &t), r[i].kind) && (t.mask & 1) &&
               t.start[0] == r[i].a && fd >= 0 &&
               pread(fd, m, 4, (off_t)(r[i].a * 512 + r[i].sb)) == 4 &&
               bo_get32le(m) == r[i].magic;
        if (fd >= 0)
            close(fd);
        ok(what, good);
        char ccmd[sizeof path + 64];       /* cp, as every system has it */
        snprintf(ccmd, sizeof ccmd, "cp %s %s", path, copy);
        tool_out(ccmd, out, sizeof out);
        snprintf(what, sizeof what, "real %s: written again byte for byte", r[i].file);
        ok(what, label_reprint_same(copy));
        unlink(copy);
        /* Named, the MBR under a label in an MBR partition is read instead. */
        if (t.base) {
            filsys_label_t mb;
            fd = open(path, O_RDONLY);
            int rm = fd >= 0 ? filsys_label_read(fd, "mbr", &mb, NULL) : -1;
            int hit = 0;
            for (int s = 1; rm == 0 && s <= 4; s++)
                hit |= (mb.mask & (1 << s)) && mb.start[s] == t.base;
            if (fd >= 0)
                close(fd);
            snprintf(what, sizeof what, "real %s: named mbr, the MBR under it", r[i].file);
            ok(what, rm == 0 && hit);
        }
    }
}

/* filsys_dev.c's whole-sector I/O, which a raw disk on the BSDs, macOS
 * and illumos needs, checked on files against plain pread/pwrite: random
 * pieces at random bytes, for sectors of 512, 2048 (a CD) and 4096, across
 * the bounce buffer's edge and past the end. */
static void sector_io_tests(void) {
    static const uint32_t ss[] = { 512, 2048, 4096 };
    const char *a = "test_matrix_sio_a.img", *b = "test_matrix_sio_b.img";
    enum { LEN = 49 * 4096 };          /* whole sectors, as a disk is */
    static uint8_t buf[LEN], got[LEN + 4096], want[LEN + 4096];
    uint32_t seed = 12345;
    for (size_t k = 0; k < sizeof ss / sizeof ss[0]; k++) {
        int fa = open(a, O_RDWR | O_CREAT | O_TRUNC, 0644);
        int fb = open(b, O_RDWR | O_CREAT | O_TRUNC, 0644);
        int good = fa >= 0 && fb >= 0;
        for (size_t i = 0; i < LEN; i++)
            buf[i] = (uint8_t)(i * 7 + k);
        good = good && pwrite(fa, buf, LEN, 0) == LEN && pwrite(fb, buf, LEN, 0) == LEN;
        for (int it = 0; good && it < 400; it++) {
            seed = seed * 1103515245u + 12345u;
            uint64_t off = (seed >> 8) % LEN;
            seed = seed * 1103515245u + 12345u;
            size_t n = 1 + (seed >> 8) % (it % 10 == 0 ? 40000 : 3000);
            if (off + n > LEN)                  /* writes stay inside the file */
                n = LEN - off;
            for (size_t i = 0; i < n; i++)
                got[i] = (uint8_t)(seed + i);
            good = pwrite(fa, got, n, (off_t)off) == (ssize_t)n &&
                   filsys_pwrite_sect(fb, got, n, off, ss[k]) == (ssize_t)n;
            /* a read that may run past the end */
            seed = seed * 1103515245u + 12345u;
            off = (seed >> 8) % (LEN + 100);
            n = 1 + (seed >> 4) % 20000;
            ssize_t ra = pread(fa, want, n, (off_t)off);
            ssize_t rb = filsys_pread_sect(fb, got, n, off, ss[k]);
            good = good && ra == rb && (ra <= 0 || !memcmp(want, got, (size_t)ra));
        }
        struct stat sa, sb;
        good = good && !fstat(fa, &sa) && !fstat(fb, &sb) && sa.st_size == sb.st_size &&
               pread(fa, want, LEN, 0) == LEN && pread(fb, got, LEN, 0) == LEN &&
               !memcmp(want, got, LEN);
        if (fa >= 0)
            close(fa);
        if (fb >= 0)
            close(fb);
        char what[96];
        snprintf(what, sizeof what, "whole-sector I/O of %u bytes = plain pread/pwrite", ss[k]);
        ok(what, good);
    }
    unlink(a);
    unlink(b);
    uint64_t sz = 0;
    uint32_t sect = 0;
    int fd = open("test_matrix_sio_c.img", O_RDWR | O_CREAT | O_TRUNC, 0644);
    ok("filsys_dev_size and filsys_dev_sector on a file",
       fd >= 0 && ftruncate(fd, 123456) == 0 && filsys_dev_size(fd, &sz) == 0 &&
       sz == 123456 && filsys_dev_sector(fd, &sect) == 0 && sect == 512);
    if (fd >= 0)
        close(fd);
    unlink("test_matrix_sio_c.img");
}

/* A "dlV2" label with one bad sector (1000) over the dlV3 one on fd, the
 * four copies 15 blocks of 512 bytes apart.  Offsets: disk_label.h. */
static int next_make_v2(int fd) {
    enum { NX = 7240, CK = 0x1c46, BAD = 0x22e };
    uint8_t *l = malloc(NX);
    int rc = l && pread(fd, l, NX, 0) == NX ? 0 : -1;
    if (!rc) {
        memcpy(l, "dlV2", 4);
        bo_put32be(l + 0x64, 32);       /* sectors a track */
        bo_put16be(l + 0x74, 4);        /* alternate groups */
        bo_put16be(l + 0x76, 256);      /* sectors a group */
        bo_put16be(l + 0x78, 16);       /* alternates a group */
        bo_put16be(l + 0x7a, 64);       /* their offset */
        memset(l + BAD, 0, CK - BAD);
        bo_put32be(l + BAD, 1000);
        bo_put32be(l + BAD + 4, 0xffffffffu);
        bo_put32be(l + 4, 0);
        bo_put16be(l + CK, 0);
        uint32_t sum = 0;
        for (size_t i = 0; i + 1 < NX; i += 2)
            sum += bo_get16be(l + i);
        sum = (sum >> 16) + (sum & 0xffff);
        if (sum > 65535)
            sum -= 65535;
        bo_put16be(l + CK, (uint16_t)sum);
        for (int i = 0; i < 4 && !rc; i++) {
            bo_put32be(l + 4, (uint32_t)i * 15);
            rc = pwrite(fd, l, NX, (off_t)i * 15 * 512) == NX ? 0 : -1;
        }
    }
    free(l);
    return rc;
}

/* The boot code at sector `at` of fd is `boot`. */
static int next_boot_at(int fd, uint32_t at, const uint8_t *boot, size_t n) {
    uint8_t *got = malloc(n);
    int same = got && pread(fd, got, n, (off_t)at * 512) == (ssize_t)n && !memcmp(got, boot, n);
    free(got);
    return same;
}

/* An optical disk's label, as NeXT's od driver keeps it: copies at blocks 0
 * and 246880 of 1024 bytes, the dlV3 bad-block table behind each.  Block 1000
 * is bad. */
static void label_next_optical_test(void) {
    enum { COPY1 = 246880, BLOCKS = 246960 };
    const char *img = "test_matrix_nextod.img";
    int fd = open(img, O_RDWR | O_CREAT | O_TRUNC, 0666);
    uint8_t *l = calloc(1, 560), *tab = calloc(1, 12288), *got = malloc(12288);
    filsys_label_t *rd = calloc(1, sizeof *rd), *spec = calloc(1, sizeof *spec);
    int made = fd >= 0 && l && tab && got && rd && spec &&
               ftruncate(fd, (off_t)BLOCKS * 1024) == 0;
    if (made) {
        memcpy(l, "dlV3", 4);
        memcpy(l + 0x44, "removable_rw_optical", 20);
        bo_put32be(l + 0x5c, 1024);
        bo_put32be(l + 0x60, 15);                  /* heads */
        bo_put32be(l + 0x64, 16);                  /* sectors a track */
        bo_put32be(l + 0x68, 1029);                /* cylinders */
        bo_put16be(l + 0x70, 256);                 /* front porch */
        bo_put16be(l + 0x74, 154);
        bo_put16be(l + 0x76, 1600);
        bo_put16be(l + 0x78, 16);
        bo_put16be(l + 0x7a, 784);
        memset(l + 0xbe, 0xff, 8 * 46);            /* no partitions */
        bo_put32be(l + 0xbe, 0);
        bo_put32be(l + 0xbe + 4, 243936);
        bo_put32be(l + 0x7c, 80);                  /* boot places, as disktab's */
        bo_put32be(l + 0x80, 168);
        bo_put32be(tab, 1000);
        bo_put32be(tab + 4, 0xffffffffu);
        for (int i = 0; i < 2 && made; i++) {
            off_t at = (off_t)(i ? COPY1 : 0) * 1024;
            bo_put32be(l + 4, i ? COPY1 : 0);
            bo_put16be(l + 558, 0);
            uint32_t sum = 0;
            for (int k = 0; k < 560; k += 2)
                sum += k == 4 || k == 6 ? 0 : bo_get16be(l + k);
            sum = (sum >> 16) + (sum & 0xffff);
            if (sum > 65535)
                sum -= 65535;
            bo_put16be(l + 558, (uint16_t)sum);
            made = pwrite(fd, l, 560, at) == 560 &&
                   pwrite(fd, tab, 12288, at + 4096) == 12288;
        }
    }
    const char *why = NULL;
    ok("next optical: the bad sector of the table behind the label is replaced",
       made && filsys_label_read(fd, NULL, rd, &why) == 0 && rd->start[0] == 512 &&
       rd->nremap == 1 && rd->remap[0].bad == 2000 && rd->remap[0].len == 2 &&
       rd->remap[0].alt == (256 + 784) * 2);
    ok("next optical: the second copy serves when the first is gone",
       made && pwrite(fd, "x", 1, 0) == 1 &&
       filsys_label_read(fd, NULL, rd, &why) == 0 && rd->nremap == 1);
    if (made) {
        spec->mask = 1;
        spec->start[0] = 512;
        spec->size[0] = 400000;
    }
    ok("next optical: a rewrite puts two copies back and keeps the table",
       made && filsys_label_write(fd, "next", spec, &why) == 0 &&
       pread(fd, got, 4, 0) == 4 && !memcmp(got, "dlV3", 4) &&
       pread(fd, got, 12288, 4096) == 12288 && !memcmp(got, tab, 12288) &&
       pread(fd, got, 12288, (off_t)COPY1 * 1024 + 4096) == 12288 && !memcmp(got, tab, 12288) &&
       filsys_label_read(fd, NULL, rd, &why) == 0 && rd->size[0] == 400000 && rd->nremap == 1);
    if (made)
        spec->size[0] = 494000;
    ok("next optical: a slice over the second copy is refused",
       made && filsys_label_write(fd, "next", spec, &why) != 0);
    if (fd >= 0)
        close(fd);
    unlink(img);
    free(l);
    free(tab);
    free(got);
    free(rd);
    free(spec);
}

/* NeXTSTEP's fast link: a volume of the old inode form with a link's target in
 * the inode and IC_FASTLINK set.  Made from a big-endian 4.4BSD volume's short
 * link; the old form has no d_type byte, so the root's are cleared. */
static void next_fastlink_test(void) {
    const char *img = "test_matrix_nextlink.img", *target = "private/dev-of-next";
    filsys_t *fs = NULL;
    const char *err = NULL;
    unlink(img);
    /* One newfs's layout on every host: what is patched below depends on it. */
    const char *mk[] = { "./mkfs.filsys", "-v", "ufs1", "-T", "openbsd", "-a", "sparc",
                         img, "8000", NULL };
    char *said = malloc(1024);
    int made = said && run_argv(mk, said, 1024) == 0 &&
               filsys_open_arch(&fs, FILSYS_UFS1, img, 0, 0, 0, 0, NULL, NULL, 0, NULL,
                                1, &err) == 0 &&
               filsys_symlink(fs, target, "/dev") == 0;
    if (fs)
        filsys_close(fs);
    /* The target lies at byte 40 of its inode; the flags are at 100. */
    size_t n = 8000 * 512, len = strlen(target), at = 0;
    uint8_t *b = malloc(n);
    int fd = open(img, O_RDWR);
    made = made && b && fd >= 0 && pread(fd, b, n, 0) == (ssize_t)n;
    for (size_t i = 40; made && !at && i + len < n; i += 4)
        if (!memcmp(b + i, target, len))
            at = i - 40;
    const byte_order_ops_t *bo = &bo_be;
    uint8_t w[8];
    /* The root's first chunk: "." is inode 2, 12 bytes, a directory. */
    static const uint8_t dot[] = { 0, 0, 0, 2, 0, 12, 4, 1, '.' };
    size_t dir = 0;
    for (size_t i = 0; made && !dir && i + 512 <= n; i += 512)
        if (!memcmp(b + i, dot, sizeof dot))
            dir = i;
    made = made && dir;
    for (size_t e = 0; made && e + 8 < 512; e += bo_get16be(b + dir + e + 4)) {
        made = pwrite(fd, "", 1, (off_t)(dir + e + 6)) == 1 && bo_get16be(b + dir + e + 4);
    }
    free(b);
    bo->put32(w, 1);
    made = made && at && pwrite(fd, w, 4, (off_t)at + 100) == 4;
    bo->put32(w, 0);                  /* fs_maxsymlinklen 0 */
    bo->put32(w + 4, 0xffffffffu);    /* fs_inodefmt -1 */
    made = made && pwrite(fd, w, 8, 8192 + 1320) == 8;
    if (fd >= 0)
        close(fd);
    char got[64] = "";
    fs = NULL;
    made = made && filsys_open_arch(&fs, FILSYS_UFS1, img, 0, 0, 0, 0, NULL, NULL, 0, NULL,
                                    1, &err) == 0;
    ok("next fast link: its target is read from the inode",
       made && filsys_readlink(fs, "/dev", got, sizeof got) == (ssize_t)len && !memcmp(got, target, len));
    ok("next fast link: a chmod keeps the target",
       made && filsys_chmod(fs, "/dev", 0700) == 0 &&
       filsys_readlink(fs, "/dev", got, sizeof got) == (ssize_t)len && !memcmp(got, target, len));
    ok("next fast link: the check is clean with it", made && fsck_is_clean("ufs1", img));
    ok("next fast link: removing it frees no block of another's",
       made && filsys_unlink(fs, "/dev", 0) == 0);
    if (fs)
        filsys_close(fs);
    ok("next fast link: the check is clean without it", made && fsck_is_clean("ufs1", img));

    /* NeXT's units: fs_fsbtodb 0, so di_blocks counts 2048-byte blocks, and
     * directory chunks of 1024.  The root is restated to suit: its count, its
     * size and its last entry, which now ends the 1024. */
    uint8_t *head = malloc(2048);
    fd = open(img, O_RDWR);
    made = made && head && fd >= 0 && pread(fd, head, 2048, 8192) == 2048 &&
           bo->get32(head + 52) == 2048 && bo->get32(head + 100) == 2;
    off_t itab = made ? (off_t)bo->get32(head + 16) * 2048 : 0;
    made = made && pread(fd, w, 4, itab + 2 * 128 + 104) == 4;
    bo->put32(w + 4, 0);
    made = made && pwrite(fd, w + 4, 4, 8192 + 100) == 4;
    bo->put32(w, bo->get32(w) / 4);
    made = made && pwrite(fd, w, 4, itab + 2 * 128 + 104) == 4;
    bo->put32(w, 0);
    bo->put32(w + 4, 1024);
    made = made && pwrite(fd, w, 8, itab + 2 * 128 + 8) == 8;
    for (off_t e = (off_t)dir; made; ) {
        made = pread(fd, w, 6, e) == 6 && bo->get16(w + 4) >= 8;
        if (!made || e + bo->get16(w + 4) >= (off_t)dir + 512) {
            bo->put16(w + 4, (uint16_t)(bo->get16(w + 4) + 512));
            made = made && pwrite(fd, w + 4, 2, e + 4) == 2;
            break;
        }
        e += bo->get16(w + 4);
    }
    static const char page[2048] = "NeXT";
    uint32_t ino = 0;
    fs = NULL;
    made = made && filsys_open_arch(&fs, FILSYS_UFS1, img, 0, 0, 0, 0, NULL, NULL, 0, NULL,
                                    1, &err) == 0 &&
           filsys_create(fs, "/f", 0100644, 0, 0, &ino) == 0 &&
           filsys_write(fs, "/f", page, sizeof page, 0) == (ssize_t)sizeof page &&
           filsys_mkdir(fs, "/d", 0755, 0, 0) == 0 &&
           filsys_symlink(fs, target, "/l") == 0;
    char again[64];
    ok("next units: a new short link is read back",
       made && filsys_readlink(fs, "/l", again, sizeof again) == (ssize_t)len &&
       !memcmp(again, target, len));
    uint32_t lino = 0;
    filsys_inode_t lip;
    if (made && filsys_lookup(fs, "/l", &lino, &lip))
        lino = 0;
    filsys_stat_t st;
    ok("next units: a file of one 2048-byte block is 2048 bytes to stat",
       made && filsys_stat_ino(fs, ino, &st) == 0 && st.bytes == 2048);
    if (fs)
        filsys_close(fs);
    ok("next units: and one block in its inode, as NeXT counts",
       made && ino < 128 && pread(fd, w, 4, itab + (off_t)ino * 128 + 104) == 4 &&
       bo->get32(w) == 1);
    static uint8_t raw[128];
    ok("next units: and lies in its inode under NeXT's flag, with no block",
       made && lino && lino < 128 && pread(fd, raw, sizeof raw, itab + (off_t)lino * 128) == 128 &&
       bo->get32(raw + 100) == 1 && bo->get32(raw + 104) == 0 &&
       !memcmp(raw + 40, target, len));
    ok("next units: the check is clean", made && fsck_is_clean("ufs1", img));
    free(head);
    if (fd >= 0)
        close(fd);
    free(said);
    unlink(img);
}

/* NeXT's label: four copies at the drive's 512-byte blocks, big-endian; a
 * damaged first copy is passed over; nothing may lie under the copies; boot
 * code goes to the label's two places; a dlV2 label's bad sectors are
 * replaced and kept.  tools/judge/next-label.sh tries it against NeXT's own
 * driver code. */
static void label_next_test(void) {
    const char *img = "test_matrix_nextlabel.img";
    enum { BOOT = 3000 };
    int fd = open(img, O_RDWR | O_CREAT | O_TRUNC, 0666);
    uint8_t *boot = malloc(BOOT), b[4] = {0}, n[4] = {0};
    filsys_label_t *spec = calloc(1, sizeof *spec), *rd = calloc(1, sizeof *rd);
    if (fd < 0 || !boot || !spec || !rd || ftruncate(fd, 8192 * 512)) {
        ok("next label test set up", 0);
        goto out;
    }
    for (int i = 0; i < BOOT; i++)
        boot[i] = (uint8_t)(i * 7 + 1);
    spec->mask = 3;
    spec->start[0] = 320;   spec->size[0] = 4000;
    spec->start[1] = 4320;
    spec->boot = boot;      spec->bootlen = BOOT;
    const char *why = NULL;
    int rc = filsys_label_write(fd, "next", spec, &why);
    ok("next label written by the library", rc == 0);
    ok("next: dlV3 at byte 0, the second copy at block 15 and naming it",
       rc == 0 && pread(fd, b, 4, 0) == 4 && !memcmp(b, "dlV3", 4) &&
       pread(fd, n, 4, 15 * 512 + 4) == 4 && bo_get32be(n) == 15);
    uint8_t g[12];
    ok("next: a new label has a geometry, 4 heads of 32 sectors",
       rc == 0 && pread(fd, g, sizeof g, 0x2c + 0x34) == sizeof g && bo_get32be(g) == 4 &&
       bo_get32be(g + 4) == 32 && bo_get32be(g + 8) == 8192 / 2 / 128);
    ok("next label reads back: a 320+4000, b to the end",
       rc == 0 && filsys_label_read(fd, NULL, rd, &why) == 0 && !strcmp(rd->kind, "next") &&
       rd->mask == 3 && rd->start[0] == 320 && rd->size[0] == 4000 && rd->start[1] == 4320 &&
       rd->size[1] == 8192 - 4320);
    ok("next: boot code at 32 and 96 kilobytes, the first place reported",
       rc == 0 && rd->bootat == 64 && next_boot_at(fd, 64, boot, BOOT) &&
       next_boot_at(fd, 192, boot, BOOT));
    ok("next: a damaged first copy is passed over",
       rc == 0 && pwrite(fd, "x", 1, 100) == 1 &&
       filsys_label_read(fd, NULL, rd, &why) == 0 && !strcmp(rd->kind, "next") && rd->mask == 3);

    spec->boot = NULL;
    spec->bootlen = 0;
    rc = filsys_label_write(fd, "next", spec, &why) || next_make_v2(fd);
    ok("next: a dlV2 label's bad sector is replaced by the first alternate",
       !rc && filsys_label_read(fd, NULL, rd, &why) == 0 && rd->nremap == 1 &&
       rd->remap[0].bad == 2000 && rd->remap[0].len == 2 && rd->remap[0].alt == 448);
    ok("next: a rewrite keeps the dlV2 version and its bad sector",
       !rc && filsys_label_write(fd, "next", spec, &why) == 0 &&
       pread(fd, b, 4, 0) == 4 && !memcmp(b, "dlV2", 4) &&
       filsys_label_read(fd, NULL, rd, &why) == 0 && rd->nremap == 1);
    spec->start[0] = 200;
    ok("next: the front porch of a label with bad sectors does not move",
       !rc && filsys_label_write(fd, "next", spec, &why) != 0);

    memset(spec, 0, sizeof *spec);
    spec->mask = 1;
    spec->start[0] = 2;  spec->size[0] = 100;
    ok("next: a slice under the label's copies is refused",
       filsys_label_write(fd, "next", spec, &why) != 0);
    spec->start[0] = 64;
    spec->boot = boot;
    spec->bootlen = BOOT;
    ok("next: boot code with no porch to hold it is refused",
       ftruncate(fd, 0) == 0 && ftruncate(fd, 8192 * 512) == 0 &&
       filsys_label_write(fd, "next", spec, &why) != 0);
out:
    if (fd >= 0)
        close(fd);
    unlink(img);
    free(boot);
    free(spec);
    free(rd);
}

static void label_probe_all_test(void) {
    const char *img = "test_matrix_probeall.img";
    unlink(img);
    int fd = open(img, O_RDWR | O_CREAT | O_TRUNC, 0666);
    int made = fd >= 0 && ftruncate(fd, 40960L * 512) == 0;
    if (fd >= 0) close(fd);
    char out[1024];
    run_fmt(out, sizeof out, "./disklabel.filsys -t freebsd -s 0:2048:16000 -s 2:2048:16000 %s 2>&1", img);
    fd = open(img, O_RDONLY);
    filsys_label_t found[8];
    int n = fd >= 0 ? filsys_label_probe_all(fd, found, 8) : 0;
    if (fd >= 0) close(fd);
    int got_fbsd = 0, got_mbr = 0;
    for (int i = 0; i < n; i++) {
        if (found[i].kind && !strcmp(found[i].kind, "freebsd")) got_fbsd = 1;
        if (found[i].kind && !strcmp(found[i].kind, "mbr")) got_mbr = 1;
    }
    ok("label_probe_all: finds both freebsd and mbr on a FreeBSD-in-MBR disk",
       made && got_fbsd && got_mbr);
    unlink(img);
}

/* A hybrid disk: the FreeBSD label inside MBR partition 1 is the disk's own,
 * and partition 2 holds a filesystem only the MBR reaches. */
static void label_hybrid_test(void) {
    const char *img = "test_matrix_hybrid.img";
    unlink(img);
    int fd = open(img, O_RDWR | O_CREAT | O_TRUNC, 0666);
    int made = fd >= 0 && ftruncate(fd, 40960L * 512) == 0;
    if (fd >= 0) close(fd);
    char out[2048];
    run_fmt(out, sizeof out, "./disklabel.filsys -t mbr -s 1:2048:16000:165 "
            "-s 2:18048:16000:99 %s 2>&1 && ./disklabel.filsys -t freebsd "
            "-s 0:2112:15000 -s 2:2048:16000 %s 2>&1 && "
            "./mkfs.filsys -v v7 -S 2 -L mbr %s 2>&1; echo rc=$?", img, img, img);
    made = made && strstr(out, "rc=0");
    run_fmt(out, sizeof out, "./findfs.filsys %s 2>&1", img);
    ok("hybrid disk: findfs lists what only the MBR reaches",
       made && strstr(out, "mbr disk label") &&
       strstr(out, "v7 filesystem in slice 2") && strstr(out, "label=mbr"));
    run_fmt(out, sizeof out, "./fsck.filsys -n %s 2>&1; echo rc=$?", img);
    ok("hybrid disk: the other label is named, not chosen",
       made && strstr(out, "label=mbr has a filesystem in slice 2") &&
       !strstr(out, "rc=0"));
    run_fmt(out, sizeof out, "./mkfs.filsys -v v7 -S 0 %s 2>&1 && "
            "./fsck.filsys -n %s 2>&1; echo rc=$?; ./findfs.filsys %s 2>&1",
            img, img, img);
    ok("hybrid disk: the inner label's filesystem is still picked, both listed",
       made && strstr(out, "(slice 0)") && strstr(out, "rc=0") &&
       strstr(out, "filesystem in slice 0") && strstr(out, "filesystem in slice 2"));
    unlink(img);
}

static void label_kinds_tests(void) {
    label_family_tests();
    label_3b2_defect_tests();
    label_e2e("unixpc floppy by disklabel.filsys", "test_matrix_l_upc.img", 40 * 2 * 8 * 512,
              "-t unixpc -g 40/2/8 -s 1:1t:", "-v sysvr2 -a 3b1 -B 1024",
              FILSYS_SVR2, 1);
    label_e2e("mbr", "test_matrix_l_mbr.img", 4 << 20,
              "-t mbr -s 1:63:2000 -s 2:2063:", "-v v7", FILSYS_V7, 2);
    label_e2e("vtoc", "test_matrix_l_vtoc.img", 4 << 20,
              "-t vtoc -g 128/4/16 -s 1:64:2000 -s 2:2064:",
              "-v sysvr4 -a i386 -B 1024", FILSYS_SVR4, 2);
    label_e2e("bsd211", "test_matrix_l_bsd.img", 4 << 20,
              "-t bsd211 -s 0:0:4000 -s 1:4000:", "-v bsd211", FILSYS_BSD211, 0);
    label_protect_test();
    label_hint_test();
    label_system_test();
    label_probe_all_test();
    label_hybrid_test();
    label_next_test();
    label_next_optical_test();
    next_fastlink_test();
    label_flat_fallback_test();
    icheck_order_tests();
    real_image_detect_tests();
    comparison_fix_tests();
    linked_dir_tests();
    sysv_freelist_tests();
    mkfs_badblock_tests();
    sysv_xenix_state_tests();
    fsck_badblock_tests();
    report_sink_tests();
    label_remap_tests();
}

void unixpc_tests(void) {
    unixpc_header_tests();
    unixpc_mkfs_tests();
    label_kinds_tests();
    sector_io_tests();
    unixpc_badblock_tests();
    unixpc_fs_tests();
    unixpc_floppy_tests();
    unixpc_rw_tests();
    unixpc_image_env();
}
