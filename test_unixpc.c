/* test_unixpc.c - test_matrix: the UNIX PC's labels, bad blocks, filesystem and boot code.
 *
 * SPDX-License-Identifier: ISC */
#include "test_matrix.h"

/* A repair prompt with end-of-input stdin (a non-tty, e.g. /dev/null or a
 * closed pipe) must decline rather than spin forever re-reading EOF.  Run the
 * query in a child bounded by an alarm: if it regresses into a spin the child
 * dies of SIGALRM and the wait reports it as a failure instead of hanging the
 * whole suite. */
void query_eof_declines(void) {
    pid_t pid = fork();
    if (pid == 0) {
        if (freopen("/dev/null", "r", stdin) == NULL)
            _exit(2);
        if (freopen("/dev/null", "w", stdout) == NULL)
            _exit(2);
        alarm(2);
        _exit(filsys_query(FILSYS_CK_ASK, "test repair") ? 1 : 0);
    }
    int st = 0;
    if (pid > 0)
        waitpid(pid, &st, 0);
    ok("interactive query declines on EOF (no spin)",
       pid > 0 && WIFEXITED(st) && WEXITSTATUS(st) == 0);
}

/* The extent-mapping primitive (filsys_bmap_ino): a written block maps to a
 * physical run, an unwritten block is a hole, and the extent clamps at the
 * first transition. */
void bmap_extent(void) {
    char img[64] = "test_matrix_bmap.img";
    unlink(img);
    if (mkfs_image(FILSYS_V7, img, 2000, NULL) != 0) { ok("bmap: mkfs", 0); return; }
    filsys_t *fs;
    if (filsys_open(&fs, FILSYS_V7, img, 0, 0, 0, 0, NULL)) { ok("bmap: open", 0); unlink(img); return; }

    uint32_t ino;
    if (filsys_create(fs, "/f", 0644, 0, 0, &ino) != 0) {
        ok("bmap: create", 0);
        filsys_close(fs);
        unlink(img);
        return;
    }

    uint8_t buf[512];
    memset(buf, 0xab, sizeof buf);
    filsys_write(fs, "/f", buf, 512, 0);      /* block 0 */
    filsys_write(fs, "/f", buf, 512, 1024);   /* block 2; block 1 stays a hole */

    uint64_t paddr, plen;
    int type;
    int r0 = filsys_bmap_ino(fs, ino, 0, 512, &paddr, &plen, &type);
    ok("bmap: written block is mapped",
       r0 == 0 && type == FILSYS_BMAP_MAPPED && paddr != 0 && plen == 512);
    int r1 = filsys_bmap_ino(fs, ino, 512, 512, &paddr, &plen, &type);
    ok("bmap: unwritten block is a hole",
       r1 == 0 && type == FILSYS_BMAP_HOLE && paddr == 0 && plen == 512);
    int r2 = filsys_bmap_ino(fs, ino, 0, 1024, &paddr, &plen, &type);
    ok("bmap: extent clamps at the hole",
       r2 == 0 && type == FILSYS_BMAP_MAPPED && plen == 512);

    filsys_close(fs);
    unlink(img);
}

/* Sector 0 of the 186 MB image, bytes past this prefix are zero. */
static const uint8_t vhb_186_prefix[] = {
    0x55, 0x51, 0x56, 0x51, 0x05, 0xe9, 0x4d, 0xca, 0x57, 0x49, 0x4e, 0x43, 0x48, 0x45, 0x05, 0x78,
    0x00, 0x10, 0x00, 0x11, 0x01, 0x10, 0x08, 0x00, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x10, 0x00, 0x00, 0x02, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0x00, 0x17,
    0x00, 0x00, 0x00, 0x01, 0x00, 0x01
};

static int contains(const uint8_t *p, size_t n, const char *s) {
    size_t m = strlen(s);
    if (m > n)
        return 0;
    for (size_t i = 0; i + m <= n; i++)
        if (memcmp(p + i, s, m) == 0)
            return 1;
    return 0;
}

static void vhb_finish(uint8_t sec[1024]) {
    bo_put32be(sec + 4, 0);
    uint32_t sum = 0;
    for (int i = 0; i < 256; i++)
        sum += bo_get32be(sec + 4 * i);
    bo_put32be(sec + 4, 0xffffffffu - sum);
}

/* Hand-built label.  starts[i] == 0 means "absent" for i != 0.  newstyle=0
 * stores a 16-bit start and a 16-bit block count in each partition word. */
static void vhb_build(uint8_t sec[1024], uint16_t cyls, uint16_t heads, uint16_t psectrk,
                      int newstyle, const uint32_t *start, const uint16_t *count) {
    memset(sec, 0, 1024);
    bo_put32be(sec, UNIXPC_MAGIC);
    memcpy(sec + 8, "WINCHE", 6);
    bo_put16be(sec + 14, cyls);
    bo_put16be(sec + 16, heads);
    bo_put16be(sec + 18, psectrk);
    bo_put16be(sec + 20, (uint16_t)(heads * psectrk));
    sec[22] = newstyle ? 0x08 : 0;
    bo_put16be(sec + 24, 512);
    for (int i = 0; i < 16; i++) {
        if (newstyle)
            bo_put32be(sec + 26 + 4 * i, start ? start[i] : 0);
        else {
            bo_put16be(sec + 26 + 4 * i, start ? (uint16_t)start[i] : 0);
            bo_put16be(sec + 28 + 4 * i, count ? count[i] : 0);
        }
    }
    bo_put32be(sec + 90, 2);  /* loader block */
    bo_put16be(sec + 94, 1);
    bo_put32be(sec + 96, 1);  /* bad-block table block */
    bo_put16be(sec + 100, 1);
    vhb_finish(sec);
}

static void bbt_checksum(uint8_t blk[1024]) {
    bo_put32be(blk, 0);
    uint32_t sum = 0;
    for (int i = 0; i < 256; i++)
        sum += bo_get32be(blk + 4 * i);
    bo_put32be(blk, 0xffffffffu - sum);
}

void unixpc_header_tests(void) {
    uint8_t sec[1024];
    memset(sec, 0, sizeof sec);
    memcpy(sec, vhb_186_prefix, sizeof vhb_186_prefix);
    unixpc_vhb_t v;
    const char *why = NULL;
    ok("186 MB header parses", unixpc_parse_vhb(sec, &v, &why) == 0);
    ok("186 MB geometry 1400/16/17",
       v.cyls == 1400 && v.heads == 16 && v.psectrk == 17 && v.sectorsz == 512);
    ok("186 MB slices at 0, 16, 516",
       v.part_start[0] == 0 && v.part_start[1] == 16 && v.part_start[2] == 516 &&
       v.part_start[3] == 0);
    ok("186 MB loader and bad-block records",
       v.loader_blk == 2 && v.loader_len == 23 && v.bbt_blk == 1 && v.bbt_len == 1);
    uint32_t origin = 0, nblocks = 0;
    ok("186 MB slice 2",
       unixpc_slice(&v, 2, &origin, &nblocks, &why) == 0 &&
       origin == 516u * 8 && nblocks == 175072);
    sec[4] ^= 0x01;
    ok("flipped checksum fails", unixpc_parse_vhb(sec, &v, &why) != 0);
    memset(sec, 0, sizeof sec);
    ok("sector 0 without the magic is no label (-ENOENT)",
       unixpc_parse_vhb(sec, &v, &why) == -ENOENT);
    {
        /* heads * psectrk past 16 bits cannot match the 16-bit pseccyl, which
         * is what bounds the disk below 2^32 sectors (unixpc_parse_vhb). */
        uint32_t big[16] = {0};
        vhb_build(sec, 65535, 65535, 2, 1, big, NULL);
        ok("geometry past 16-bit sectors per cylinder fails",
           unixpc_parse_vhb(sec, &v, &why) != 0);
    }

    uint32_t st[16] = {0};
    vhb_build(sec, 32, 4, 17, 1, st, NULL);
    ok("32/4/17 header parses", unixpc_parse_vhb(sec, &v, &why) == 0);
    ok("32/4/17 is not special-cased",
       v.cyls == 32 && v.heads == 4 && v.psectrk == 17 && v.blocks_per_track == 8);

    /* The UNIX PC floppy, as AT&T's SVR4 cpiopc.c (upchead) labels it: 40
     * cylinders, 2 heads, 8 sectors a track, new-style table, slice 1 from
     * track 1.  An even sector count has no spare: all 8 sectors are data,
     * 4 blocks a track. */
    {
        uint32_t fst[16] = {0};
        fst[1] = 1;
        vhb_build(sec, 40, 2, 8, 1, fst, NULL);
        uint32_t fo = 0, fn = 0, flba[2] = {0, 0};
        ok("floppy 40/2/8 label parses, no spare, 4 blocks a track",
           unixpc_parse_vhb(sec, &v, &why) == 0 && v.spare == 0 &&
           v.blocks_per_track == 4);
        ok("floppy slice 1 is tracks 1..79 (316 blocks)",
           unixpc_slice(&v, 1, &fo, &fn, &why) == 0 && fo == 4 && fn == 316);
        ok("floppy: a track's last block uses its last sector (6, 7)",
           unixpc_map_block(&v, 3, flba, &why) == 0 && flba[0] == 6 && flba[1] == 7);
        uint32_t hst[16] = {0};
        vhb_build(sec, 32, 4, 17, 1, hst, NULL);
        ok("Winchester 17 sectors: a spare, so 8 blocks and sector 16 unused",
           unixpc_parse_vhb(sec, &v, &why) == 0 && v.spare == 1 &&
           v.blocks_per_track == 8 &&
           unixpc_map_block(&v, 7, flba, &why) == 0 && flba[1] == 15);
    }

    /* The 67 MB label's geometry and slice starts, built the same way. */
    st[0] = 0; st[1] = 8; st[2] = 633;
    vhb_build(sec, 1024, 8, 17, 1, st, NULL);
    ok("67 MB geometry header parses", unixpc_parse_vhb(sec, &v, &why) == 0);
    ok("67 MB slice 2",
       v.cyls == 1024 && v.heads == 8 && v.psectrk == 17 &&
       unixpc_slice(&v, 2, &origin, &nblocks, &why) == 0 &&
       origin == 633u * 8 && nblocks == 60472);

    uint32_t lba[2];
    unixpc_vhb_t g186 = {0};
    memset(sec, 0, sizeof sec);
    memcpy(sec, vhb_186_prefix, sizeof vhb_186_prefix);
    unixpc_parse_vhb(sec, &g186, &why);
    ok("root block maps to 14588/14589",
       unixpc_map_block(&g186, 516u * 8 + 2737, lba, &why) == 0 &&
       lba[0] == 14588 && lba[1] == 14589);
    vhb_build(sec, 32, 4, 17, 1, NULL, NULL);
    unixpc_parse_vhb(sec, &v, &why);
    ok("32/4/17 block 0 is LBAs 0 and 1",
       unixpc_map_block(&v, 0, lba, &why) == 0 && lba[0] == 0 && lba[1] == 1);
    ok("32/4/17 block 8 is LBA 17 not 16",
       unixpc_map_block(&v, 8, lba, &why) == 0 && lba[0] == 17 && lba[1] == 18);
    ok("one block past the disk fails",
       unixpc_map_block(&v, 32u * 4 * 8, lba, &why) != 0);

    uint32_t ost[16] = {0, 2, 10};
    uint16_t ocnt[16] = {16, 1000, 8};
    vhb_build(sec, 32, 4, 17, 0, ost, ocnt);
    ok("old-style header parses", unixpc_parse_vhb(sec, &v, &why) == 0 && !v.newstyle);
    ok("old-style count that crosses the next start fails",
       unixpc_slice(&v, 1, &origin, &nblocks, &why) != 0);
}

static int write_bbt_image(const char *path, const uint8_t bbt[1024], uint16_t cyls,
                           uint16_t heads) {
    uint8_t sec[1024];
    uint32_t st[16] = {0};
    vhb_build(sec, cyls, heads, 17, 1, st, NULL);
    unixpc_vhb_t v;
    const char *why = NULL;
    if (unixpc_parse_vhb(sec, &v, &why))
        return -1;
    uint64_t bytes = (uint64_t)v.tracks * v.psectrk * 512;
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0666);
    if (fd < 0)
        return -1;
    if (ftruncate(fd, (off_t)bytes) < 0) { close(fd); return -1; }
    uint32_t lba[2];
    if (unixpc_map_block(&v, 1, lba, &why)) { close(fd); return -1; }
    if (pwrite(fd, sec, 1024, 0) != 1024 ||
        pwrite(fd, bbt, 512, (off_t)lba[0] * 512) != 512 ||
        pwrite(fd, bbt + 512, 512, (off_t)lba[1] * 512) != 512) {
        close(fd);
        return -1;
    }
    close(fd);
    return 0;
}

void unixpc_badblock_tests(void) {
    const char *img = "test_matrix_unixpc_bbt.img";
    uint8_t bbt[1024];
    {
        /* F10: the 3.51 driver holds 127 entries (bb[1..127]).  A full first
         * block linking to a second is not read further -- here the second is
         * garbage, which reading it would refuse -- and the 127 stay in force,
         * as the driver ignores its own overflow report. */
        memset(bbt, 0, sizeof bbt);
        bo_put16be(bbt + 4, 2);   /* next table block: logical block 2 */
        for (int i = 0; i < 127; i++) {
            uint8_t *c = bbt + (i + 1) * 8;
            bo_put16be(c, (uint16_t)(1 + i % 60));   /* cylinder */
            bo_put16be(c + 2, (uint16_t)(i / 60));   /* sector in cylinder */
            bo_put16be(c + 4, (uint16_t)(i + 1));    /* alternate track */
        }
        bbt_checksum(bbt);
        unlink(img);
        int made = write_bbt_image(img, bbt, 70, 2) == 0;
        filsys_edition_t e1 = {0};
        e1.fd = made ? open(img, O_RDONLY) : -1;
        e1.io = &filsys_io_file;
        const char *w1 = NULL;
        int b1 = e1.fd >= 0 ? unixpc_bind(&e1, 0, &w1) : -99;
        if (b1) printf("# bind: %d %s\n", b1, w1 ? w1 : "");
        ok("a full 127-entry bad-block table binds without reading on",
           b1 == 0);
        filsys_io_release(&e1);
        if (e1.fd >= 0)
            close(e1.fd);
        unlink(img);
    }
    {
        /* F11: with no slice named, a refused table is reported with its
         * reason, not only as "no filesystem in any slice". */
        memset(bbt, 0, sizeof bbt);
        for (int i = 0; i < 2; i++) {   /* two bad sectors, one alternate */
            uint8_t *c = bbt + (i + 1) * 8;
            bo_put16be(c, 1);
            bo_put16be(c + 2, (uint16_t)i);
            bo_put16be(c + 4, 3);
        }
        bbt_checksum(bbt);
        unlink(img);
        int made = write_bbt_image(img, bbt, 70, 2) == 0;
        int pfd = made ? open(img, O_RDONLY) : -1;
        int sl = FILSYS_SLICE_NONE;
        const char *pw = NULL;
        int prc = pfd >= 0 ? filsys_label_pick(pfd, NULL, 0, &sl, &pw) : 0;
        ok("an unbindable label says why, with no slice named",
           prc < 0 && pw && strstr(pw, "share one alternate"));
        if (pfd >= 0)
            close(pfd);
        unlink(img);
    }
    {
        /* A label with no bad-block table (length 0) binds, and no sector is
         * remapped. */
        memset(bbt, 0, sizeof bbt);
        unlink(img);
        int made = write_bbt_image(img, bbt, 4, 2) == 0;
        int fd0 = made ? open(img, O_RDWR) : -1;
        uint8_t l0[1024];
        if (fd0 >= 0 && pread(fd0, l0, 1024, 0) == 1024) {
            bo_put16be(l0 + 100, 0);
            vhb_finish(l0);
            made = pwrite(fd0, l0, 1024, 0) == 1024;
        } else {
            made = 0;
        }
        if (fd0 >= 0)
            close(fd0);
        filsys_edition_t e0 = {0};
        e0.fd = made ? open(img, O_RDONLY) : -1;
        e0.io = &filsys_io_file;
        const char *w0 = NULL;
        ok("label with no bad-block table binds",
           e0.fd >= 0 && unixpc_bind(&e0, 0, &w0) == 0);
        filsys_io_release(&e0);
        if (e0.fd >= 0)
            close(e0.fd);
        unlink(img);
    }
    memset(bbt, 0, sizeof bbt);
    /* cyl 0, physical sector 8 (not the label), alternate track 1. */
    bo_put16be(bbt + 6, 1);
    bo_put16be(bbt + 8, 0);
    bo_put16be(bbt + 10, 8);
    bo_put16be(bbt + 12, 1);
    bo_put16be(bbt + 14, 0);
    bbt_checksum(bbt);
    unlink(img);
    if (write_bbt_image(img, bbt, 4, 2)) { ok("bbt image", 0); return; }
    /* Logical block 4 is LBAs 8 and 9.  Spare of track 1 is LBA 33. */
    int fd = open(img, O_RDWR);
    uint8_t bad[512], spare[512];
    memset(bad, 0x11, sizeof bad);
    memset(spare, 0x22, sizeof spare);
    if (fd < 0 || pwrite(fd, bad, 512, 8 * 512) != 512 ||
        pwrite(fd, spare, 512, 33 * 512) != 512)
        ok("bad-block test: the marks are written", 0);
    if (fd >= 0)
        close(fd);

    filsys_edition_t ed = {0};
    ed.fd = open(img, O_RDONLY);
    ed.io = &filsys_io_file;
    const char *why = NULL;
    int rc = unixpc_bind(&ed, 0, &why);
    ok("bad-block table binds", rc == 0);
    uint8_t got[512];
    ok("read of bad sector returns the spare",
       rc == 0 && ed.io->read(&ed, got, 512, 4 * 1024) == 0 && memcmp(got, spare, 512) == 0);
    filsys_io_release(&ed);
    if (ed.fd >= 0)
        close(ed.fd);

    /* nxtind cycle: entry 1 -> 2 -> 1.  The 3.51 driver ignores nxtind
     * (gd.c: "Ignore disk index"), so this table is good. */
    memset(bbt, 0, sizeof bbt);
    bo_put16be(bbt + 6, 2);
    bo_put16be(bbt + 8, 0); bo_put16be(bbt + 10, 1); bo_put16be(bbt + 12, 0); bo_put16be(bbt + 14, 2);
    bo_put16be(bbt + 16, 0); bo_put16be(bbt + 18, 2); bo_put16be(bbt + 20, 1); bo_put16be(bbt + 22, 1);
    bbt_checksum(bbt);
    write_bbt_image(img, bbt, 4, 2);
    ed = (filsys_edition_t){0};
    ed.fd = open(img, O_RDONLY);
    ed.io = &filsys_io_file;
    ok("nxtind cycle is ignored, as the driver ignores nxtind",
       unixpc_bind(&ed, 0, &why) == 0);
    filsys_io_release(&ed);
    if (ed.fd >= 0)
        close(ed.fd);

    /* A table block with no end cell, its cells all naming one sector, that
     * links back to itself: gdldbbtbl adds the sector once, then every cell
     * is a duplicate, its index never reaches the table's size (128), and
     * it reads the block for ever. */
    memset(bbt, 0, sizeof bbt);
    bo_put16be(bbt + 4, 1);   /* next table block: itself (logical block 1) */
    for (int i = 1; i < 128; i++) {
        bo_put16be(bbt + 8 * i, 0);
        bo_put16be(bbt + 8 * i + 2, 8);
        bo_put16be(bbt + 8 * i + 4, 1);
    }
    bbt_checksum(bbt);
    write_bbt_image(img, bbt, 4, 2);
    ed = (filsys_edition_t){0};
    ed.fd = open(img, O_RDONLY);
    ed.io = &filsys_io_file;
    ok("a bad-block table chain that loops is refused (the driver hangs)",
       unixpc_bind(&ed, 0, &why) != 0);
    if (ed.fd >= 0)
        close(ed.fd);

    /* Replacement (cyl 0 track 1 spare, sector 33) is itself listed bad. */
    memset(bbt, 0, sizeof bbt);
    bo_put16be(bbt + 6, 2);
    bo_put16be(bbt + 8, 0); bo_put16be(bbt + 10, 2); bo_put16be(bbt + 12, 1); bo_put16be(bbt + 14, 2);
    bo_put16be(bbt + 16, 0); bo_put16be(bbt + 18, 33); bo_put16be(bbt + 20, 0); bo_put16be(bbt + 22, 0);
    bbt_checksum(bbt);
    write_bbt_image(img, bbt, 4, 2);
    ed = (filsys_edition_t){0};
    ed.fd = open(img, O_RDONLY);
    ed.io = &filsys_io_file;
    ok("replacement that is itself bad fails", unixpc_bind(&ed, 0, &why) != 0);
    if (ed.fd >= 0)
        close(ed.fd);

    /* Two bad sectors on cylinder 0 (8 and 10) sent to one alternate (the
     * spare of track 1): a write to one would overwrite the other. */
    memset(bbt, 0, sizeof bbt);
    bo_put16be(bbt + 6, 2);
    bo_put16be(bbt + 8, 0); bo_put16be(bbt + 10, 8);  bo_put16be(bbt + 12, 1); bo_put16be(bbt + 14, 0);
    bo_put16be(bbt + 16, 0); bo_put16be(bbt + 18, 10); bo_put16be(bbt + 20, 1); bo_put16be(bbt + 22, 0);
    bbt_checksum(bbt);
    write_bbt_image(img, bbt, 4, 2);
    ed = (filsys_edition_t){0};
    ed.fd = open(img, O_RDONLY);
    ed.io = &filsys_io_file;
    ok("two bad sectors sharing one alternate fail", unixpc_bind(&ed, 0, &why) != 0);
    if (ed.fd >= 0)
        close(ed.fd);

    /* Slice 0 starts at track 0: a write through it must not reach the
     * volume home block (sector 0) or the bad-block table (logical block 1). */
    memset(bbt, 0, sizeof bbt);
    bbt_checksum(bbt);
    write_bbt_image(img, bbt, 4, 2);
    ed = (filsys_edition_t){0};
    ed.fd = open(img, O_RDWR);
    ed.io = &filsys_io_file;
    {
        uint8_t z[512];
        memset(z, 0, sizeof z);
        int bound = unixpc_bind(&ed, 0, &why) == 0;
        ok("write onto the label through slice 0 is refused",
           bound && ed.io->write(&ed, z, 512, 0) == -EROFS);
        ok("write onto the bad-block table through slice 0 is refused",
           bound && ed.io->write(&ed, z, 512, 1024) == -EROFS);
        ok("write elsewhere in slice 0 is allowed",
           bound && ed.io->write(&ed, z, 512, 2048) == 0);
        filsys_io_release(&ed);
    }
    if (ed.fd >= 0)
        close(ed.fd);
    unlink(img);
}

static int mkfs_sysv_be(const char *img, uint32_t blocks) {
    int fd = open(img, O_RDWR | O_CREAT | O_TRUNC, 0666);
    if (fd < 0)
        return -1;
    if (ftruncate(fd, (off_t)blocks * 1024) < 0) { close(fd); return -1; }
    filsys_mkfs_opts_t opts;
    memset(&opts, 0, sizeof opts);
    opts.blocks = blocks;
    opts.bsize = 1024;
    opts.arch = "68k";
    uint64_t written = 0;
    const char *err = NULL;
    int rc = filsys_mkfs(FILSYS_SVR2, &filsys_io_file, fd, 0, &opts, &written, &err);
    if (rc == 0 && written && ftruncate(fd, (off_t)written) < 0)
        rc = -1;
    close(fd);
    return rc;
}

static int seed_names(const char *img) {
    filsys_t *fs = NULL;
    if (filsys_open_arch(&fs, FILSYS_SVR2, img, 0, 0, 0, 0, NULL, "68k", 0, NULL, 0, NULL))
        return -1;
    const char *dirs[] = { "/bin", "/etc", "/usr", "/unix", "/UNIX3.51" };
    int rc = 0;
    /* /pad: 16 blocks of a known pattern, right after the root directory
     * (allocation runs up the disk from the i-list, as System V's fsck -s
     * lays the free list), so that on the scattered disk it crosses the
     * spare sectors at the end of the slice's first and second tracks */
    uint8_t pad[16 * 1024];
    for (size_t i = 0; i < sizeof pad; i++)
        pad[i] = (uint8_t)(i * 7 + 3);
    uint32_t pino;
    if (filsys_create(fs, "/pad", S_IFREG | 0644, 0, 0, &pino) ||
        filsys_write(fs, "/pad", pad, sizeof pad, 0) != (ssize_t)sizeof pad)
        rc = -1;
    for (int i = 0; i < 5; i++)
        if (filsys_mkdir(fs, dirs[i], 0755, 0, 0))
            rc = -1;
    if (filsys_close(fs))
        rc = -1;
    return rc;
}

static int scatter_fs(int flat, int disk, const unixpc_vhb_t *v, int slice, uint32_t fsize) {
    uint32_t origin = 0, nblocks = 0;
    const char *why = NULL;
    if (unixpc_slice(v, slice, &origin, &nblocks, &why) || fsize > nblocks)
        return -1;
    uint8_t blk[1024];
    for (uint32_t b = 0; b < fsize; b++) {
        uint32_t lba[2];
        if (unixpc_map_block(v, origin + b, lba, &why))
            return -1;
        if (pread(flat, blk, 1024, (off_t)b * 1024) != 1024)
            return -1;
        if (pwrite(disk, blk, 512, (off_t)lba[0] * 512) != 512 ||
            pwrite(disk, blk + 512, 512, (off_t)lba[1] * 512) != 512)
            return -1;
    }
    return 0;
}

static int make_disk(const char *path, const unixpc_vhb_t *v, const uint8_t sec[1024],
                     const uint8_t *bbt) {
    uint64_t bytes = (uint64_t)v->tracks * v->psectrk * 512;
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0666);
    if (fd < 0)
        return -1;
    if (ftruncate(fd, (off_t)bytes) < 0) { close(fd); return -1; }
    uint8_t fill[512];
    memset(fill, 0xa5, sizeof fill);
    for (uint64_t off = 0; off < bytes; off += 512)
        if (pwrite(fd, fill, 512, (off_t)off) != 512) { close(fd); return -1; }
    uint32_t lba[2];
    const char *why = NULL;
    if (pwrite(fd, sec, 1024, 0) != 1024 || unixpc_map_block(v, v->bbt_blk, lba, &why) ||
        pwrite(fd, bbt, 512, (off_t)lba[0] * 512) != 512 ||
        pwrite(fd, bbt + 512, 512, (off_t)lba[1] * 512) != 512) {
        close(fd);
        return -1;
    }
    return fd;
}

static int root_has(filsys_t *fs, const char *name) {
    filsys_iter_t it;
    if (filsys_dir_seek(fs, filsys_rootino(fs), 0, &it) != 0)
        return 0;
    uint32_t ino; const char *n; uint16_t namlen; uint64_t next;
    int found = 0;
    size_t want = strlen(name);
    while (filsys_dir_next(&it, &ino, &n, &namlen, &next) == 1) {
        if (namlen == want && memcmp(n, name, want) == 0)
            found = 1;
    }
    filsys_dir_release(&it);
    return found;
}

int tool_out(const char *cmd, char *out, size_t n) {
    snprintf(out, n, "%s", tool_says(cmd));
    return 0;
}

void unixpc_fs_tests(void) {
    const char *flat = "test_matrix_unixpc_flat.img";
    const char *img = "test_matrix_unixpc.img";
    unlink(flat);
    unlink(img);
    const char *err = NULL;
    filsys_t *dummy = NULL;
    ok("slice= rejects offset",
       filsys_open_disk(&dummy, FILSYS_SVR2, img, 1, 512, 0, 0, NULL, NULL, 0, NULL,
                        0, &err, 2, NULL) == -EINVAL);

    if (mkfs_sysv_be(flat, 80) || seed_names(flat)) {
        ok("unixpc fixture", 0);
        unlink(flat);
        return;
    }
    /* The 2-byte-aligned 68k superblock is a property of the CPU, not of the
     * disk label: mkfs -a 68k writes it, and a flat image opens and is
     * detected with no option. */
    {
        uint8_t fsb[512];
        int ffd = open(flat, O_RDONLY);
        ok("mkfs -a 68k writes magic at 496, s_fsize at 2, s_type at 500",
           ffd >= 0 && pread(ffd, fsb, 512, 512) == 512 &&
           bo_get32be(fsb + 496) == 0xfd187e20u && bo_get32be(fsb + 2) == 80 &&
           bo_get32be(fsb + 500) == 2);
        if (ffd >= 0)
            close(ffd);
        const char *b3 = "test_matrix_3b2.img";
        filsys_mkfs_opts_t o3;
        memset(&o3, 0, sizeof o3);
        o3.arch = "3b2";
        o3.bsize = 1024;
        o3.blocks = 80;
        uint64_t w3 = 0;
        const char *e3 = NULL;
        int fd3 = open(b3, O_RDWR | O_CREAT | O_TRUNC, 0666);
        int made = fd3 >= 0 && ftruncate(fd3, 80 * 1024) == 0 &&
                   filsys_mkfs(FILSYS_SVR2, &filsys_io_file, fd3, 0, &o3, &w3, &e3) == 0;
        ok("mkfs -a 3b2 keeps the 4-byte layout (magic at 504)",
           made && pread(fd3, fsb, 512, 512) == 512 &&
           bo_get32be(fsb + 504) == 0xfd187e20u && bo_get32be(fsb + 4) == 80);
        if (fd3 >= 0)
            close(fd3);
        unlink(b3);
    }
    {
        filsys_t *f68 = NULL;
        ok("flat 68k sysvr2 opens (magic at 496 names the packing)",
           filsys_open(&f68, FILSYS_SVR2, flat, 1, 0, 0, 0, NULL) == 0);
        if (f68) {
            ok("flat 68k root lists UNIX3.51", root_has(f68, "UNIX3.51"));
            filsys_close(f68);
        }
        int dfd = open(flat, O_RDONLY);
        filsys_detect_t det;
        const char *dwhy = NULL;
        ok("flat 68k sysvr2 is autodetected",
           dfd >= 0 && filsys_detect(&det, dfd, 0, 80 * 1024, -1, &dwhy) == 0 &&
           det.edition == FILSYS_SVR2);
        if (dfd >= 0)
            close(dfd);
    }
    uint8_t sec[1024];
    uint32_t st[16] = {0, 0, 20};
    vhb_build(sec, 16, 4, 17, 1, st, NULL);
    unixpc_vhb_t v;
    const char *why = NULL;
    if (unixpc_parse_vhb(sec, &v, &why)) { ok("unixpc disk label", 0); unlink(flat); return; }
    ok("fixture geometry is not 1400/16/17",
       !(v.cyls == 1400 && v.heads == 16 && v.psectrk == 17));
    uint32_t origin = 0, nblocks = 0;
    unixpc_slice(&v, 2, &origin, &nblocks, &why);
    ok("fixture slice does not start at track 0", origin != 0);

    uint8_t bbt[1024];
    memset(bbt, 0, sizeof bbt);
    bo_put32be(bbt, 0xffffffffu);
    int disk = make_disk(img, &v, sec, bbt);
    int flatfd = open(flat, O_RDONLY);
    int scattered = disk >= 0 && flatfd >= 0 && scatter_fs(flatfd, disk, &v, 2, 80) == 0;
    if (flatfd >= 0) close(flatfd);
    if (disk >= 0) close(disk);
    ok("unixpc image scattered", scattered);
    if (!scattered) { unlink(flat); unlink(img); return; }

    filsys_t *fs = NULL;
    int rc = filsys_open_disk(&fs, FILSYS_SVR2, img, 1, 0, 0, 0, NULL, NULL, 0, NULL,
                              0, &err, 2, NULL);
    ok("open read-only through slice 2", rc == 0 && fs);
    if (rc == 0) {
        /* /pad spans blocks past both spares: every byte comes back */
        uint8_t pad[16 * 1024];
        uint32_t pino = 0;
        filsys_inode_t ip;
        int same = filsys_lookup(fs, "/pad", &pino, NULL) == 0 &&
                   filsys_read_inode(fs, pino, &ip) == 0 && ip.addr[9] >= 16 &&
                   filsys_read(fs, "/pad", pad, sizeof pad, 0) == (ssize_t)sizeof pad;
        for (size_t i = 0; same && i < sizeof pad; i++)
            same = pad[i] == (uint8_t)(i * 7 + 3);
        ok("a file across two spare sectors reads back whole", same);
        ok("root lists bin", root_has(fs, "bin"));
        ok("root lists etc", root_has(fs, "etc"));
        ok("root lists usr", root_has(fs, "usr"));
        ok("root lists unix", root_has(fs, "unix"));
        ok("root lists UNIX3.51", root_has(fs, "UNIX3.51"));
        filsys_close(fs);
    }
    ok("flat mount of a unixpc image fails",
       filsys_open(&dummy, FILSYS_SVR2, img, 1, 0, 0, 0, NULL) != 0);

    filsys_edition_t ed = {0};
    ed.fd = open(img, O_RDONLY);
    ed.io = &filsys_io_file;
    ok("bound superblock uses packed offsets",
       unixpc_bind(&ed, 2, &why) == 0);
    if (ed.io_state) {
        uint8_t sb[512];
        uint8_t raw[1024];
        int rd = ed.io->read(&ed, sb, 512, 512);
        uint16_t isize = bo_get16be(sb);
        uint64_t poff = 0, plen = 0;
        ed.io->span(&ed, &poff, &plen);
        ssize_t n = pread(ed.fd, raw, sizeof raw,
                          (off_t)(poff + 512 + (uint64_t)isize * 1024));
        ok("packed magic at 496, s_fsize at 2, s_type 2 at 500",
           rd == 0 && bo_get32be(sb + 496) == 0xfd187e20u &&
           bo_get32be(sb + 2) == 80 && bo_get32be(sb + 500) == 2);
        ok("linear superblock-plus-isize offset lacks the names",
           n < 0 || !contains(raw, (size_t)n, "UNIX3.51"));
        filsys_io_release(&ed);
    }
    if (ed.fd >= 0)
        close(ed.fd);

    char cmd[512], out[4096];
    snprintf(cmd, sizeof cmd, "./fsck.filsys -n -v sysvr2 -S 2 %s 2>&1", img);
    tool_out(cmd, out, sizeof out);
    ok("fsck -n reports no errors", strstr(out, "errors=0") != NULL);
    snprintf(cmd, sizeof cmd, "./fsck.filsys -n %s 2>&1", img);
    tool_out(cmd, out, sizeof out);
    ok("fsck with no options finds slice 2 and reports no errors",
       strstr(out, "(slice 2)") && strstr(out, "errors=0"));
    if (access("./mount.filsys", X_OK) == 0) {   /* built only with FUSE */
        snprintf(cmd, sizeof cmd, "./mount.filsys -c %s >/dev/null 2>&1; echo rc=$?", img);
        tool_out(cmd, out, sizeof out);
        ok("mount -c with no options finds slice 2", strstr(out, "rc=0") != NULL);
    } else {
        skip("mount -c finds a slice", "mount.filsys is not built (no FUSE)");
    }
    snprintf(cmd, sizeof cmd, "./mount.filsys -o slice=1 -c %s 2>&1; echo rc=$?", img);
    tool_out(cmd, out, sizeof out);
    ok("mount -c on an empty slice fails", strstr(out, "rc=0") == NULL);
    snprintf(cmd, sizeof cmd, "./fsck.filsys -n -S 2 %s 2>&1; echo rc=$?", flat);
    tool_out(cmd, out, sizeof out);
    ok("fsck -S on an image with no label fails",
       strstr(out, "no disk label") && strstr(out, "rc=0") == NULL);
    snprintf(cmd, sizeof cmd, "./findfs.filsys %s 2>&1", img);
    tool_out(cmd, out, sizeof out);
    ok("findfs reads the label and prints sysvr2 and slice=2",
       strstr(out, "unixpc disk label") && strstr(out, "sysvr2") &&
       strstr(out, "-o slice=2"));
    unlink(flat);
    unlink(img);
}

void unixpc_rw_tests(void) {
    const char *flat1 = "test_matrix_unixpc_f1.img";
    const char *flat2 = "test_matrix_unixpc_f2.img";
    const char *img = "test_matrix_unixpc_rw.img";
    unlink(flat1); unlink(flat2); unlink(img);
    if (mkfs_sysv_be(flat1, 80) || mkfs_sysv_be(flat2, 80) ||
        0) {
        ok("unixpc rw fixture", 0);
        unlink(flat1); unlink(flat2);
        return;
    }
    uint8_t sec[1024];
    uint32_t st[16] = {0, 4, 20};
    vhb_build(sec, 16, 4, 17, 1, st, NULL);
    unixpc_vhb_t v;
    const char *why = NULL;
    if (unixpc_parse_vhb(sec, &v, &why)) { ok("unixpc rw label", 0); return; }

    /* Bad sector: first half of slice 2's logical block 0.  Alternate is the
     * spare of the next head on that cylinder; altblk is the absolute track
     * (gdhd.c: cyl = altblk / heads). */
    uint32_t origin = 0, nblocks = 0;
    unixpc_slice(&v, 2, &origin, &nblocks, &why);
    uint32_t lba[2];
    unixpc_map_block(&v, origin, lba, &why);
    uint32_t bad_lba = lba[0];
    uint32_t cyl = bad_lba / v.pseccyl;
    uint16_t badblk = (uint16_t)(bad_lba % v.pseccyl);
    uint16_t alt = (uint16_t)(cyl * v.heads + 1);
    uint32_t alt_lba = (uint32_t)alt * v.psectrk + (v.psectrk - 1);
    uint8_t bbt[1024];
    memset(bbt, 0, sizeof bbt);
    bo_put16be(bbt + 6, 1);
    bo_put16be(bbt + 8, (uint16_t)cyl);
    bo_put16be(bbt + 10, badblk);
    bo_put16be(bbt + 12, alt);
    bbt_checksum(bbt);

    int disk = make_disk(img, &v, sec, bbt);
    int f1 = open(flat1, O_RDONLY), f2 = open(flat2, O_RDONLY);
    int okscatter = disk >= 0 && f1 >= 0 && f2 >= 0 &&
                    scatter_fs(f1, disk, &v, 1, 80) == 0 &&
                    scatter_fs(f2, disk, &v, 2, 80) == 0;
    if (f1 >= 0) close(f1);
    if (f2 >= 0) close(f2);
    if (disk >= 0) {
        uint8_t mark[512];
        memset(mark, 0x5a, sizeof mark);
        if (pwrite(disk, mark, 512, (off_t)bad_lba * 512) != 512)
            ok("bad-sector test: the mark is written", 0);
        close(disk);
    }
    ok("unixpc rw image", okscatter);
    if (!okscatter) { unlink(flat1); unlink(flat2); unlink(img); return; }

    const char *err = NULL;
    filsys_t *fs = NULL;
    int rc = filsys_open_disk(&fs, FILSYS_SVR2, img, 0, 0, 0, 0, NULL, NULL, 0, NULL,
                              0, &err, 2, NULL);
    ok("unixpc read-write open", rc == 0);
    if (rc == 0) {
        char payload[] = "hello unixpc";
        ok("unixpc create", filsys_create(fs, "/hello", 0644, 0, 0, NULL) == 0);
        ok("unixpc write",
           filsys_write(fs, "/hello", payload, sizeof payload, 0) == (ssize_t)sizeof payload);
        char back[32];
        memset(back, 0, sizeof back);
        ok("unixpc read back",
           filsys_read(fs, "/hello", back, sizeof payload, 0) == (ssize_t)sizeof payload &&
           memcmp(back, payload, sizeof payload) == 0);

        pid_t pid = fork();
        if (pid == 0) {
            filsys_t *fs2 = NULL;
            _exit(filsys_open_disk(&fs2, FILSYS_SVR2, img, 0, 0, 0, 0, NULL, NULL, 0,
                                   NULL, 0, &err, 2, NULL) == -EBUSY ? 0 : 1);
        }
        int stt = 0;
        if (pid > 0)
            waitpid(pid, &stt, 0);
        ok("second read-write open of the same slice returns -EBUSY",
           pid > 0 && WIFEXITED(stt) && WEXITSTATUS(stt) == 0);

        filsys_t *other = NULL;
        ok("two slices both succeed",
           filsys_open_disk(&other, FILSYS_SVR2, img, 0, 0, 0, 0, NULL, NULL, 0,
                            NULL, 0, &err, 1, NULL) == 0);
        if (other)
            filsys_close(other);
        filsys_close(fs);
    }

    disk = open(img, O_RDONLY);
    int spares_ok = disk >= 0;
    for (uint32_t t = 0; spares_ok && t < v.tracks; t++) {
        uint32_t spare = t * v.psectrk + (v.psectrk - 1);
        if (spare == alt_lba)
            continue; /* checked after the alternate write */
        uint8_t b;
        if (pread(disk, &b, 1, (off_t)spare * 512) != 1 || b != 0xa5)
            spares_ok = 0;
    }
    ok("spare sectors stay 0xa5", spares_ok);
    if (disk >= 0) close(disk);

    filsys_edition_t ed = {0};
    ed.fd = open(img, O_RDWR);
    ed.io = &filsys_io_file;
    rc = unixpc_bind(&ed, 2, &why);
    uint8_t pat[512];
    memset(pat, 0x3c, sizeof pat);
    ok("bad-sector write is accepted",
       rc == 0 && ed.io->write(&ed, pat, 512, 0) == 0);
    filsys_io_release(&ed);
    if (ed.fd >= 0) close(ed.fd);
    disk = open(img, O_RDONLY);
    uint8_t gotb[512], gota[512];
    int nb = disk >= 0 && pread(disk, gotb, 512, (off_t)bad_lba * 512) == 512;
    int na = disk >= 0 && pread(disk, gota, 512, (off_t)alt_lba * 512) == 512;
    if (disk >= 0) close(disk);
    int bad_same = 1, alt_new = 1;
    for (int i = 0; i < 512; i++) {
        if (gotb[i] != 0x5a) bad_same = 0;
        if (gota[i] != 0x3c) alt_new = 0;
    }
    ok("bad physical sector is unchanged", nb && bad_same);
    ok("write landed in the alternate", na && alt_new);

    unlink(flat1); unlink(flat2); unlink(img);
}

void unixpc_image_env(void) {
    const char *path = getenv("FILSYS_UNIXPC_IMAGE");
    if (!path || !path[0]) {
        skip("a real UNIX PC image", "FILSYS_UNIXPC_IMAGE names none");
        return;
    }
    int fd = open(path, O_RDONLY);
    if (fd < 0) { ok("unixpc image opens", 0); return; }
    uint8_t sec[1024];
    if (read(fd, sec, 1024) != 1024) { ok("unixpc image label", 0); close(fd); return; }
    close(fd);
    unixpc_vhb_t v;
    const char *why = NULL;
    if (unixpc_parse_vhb(sec, &v, &why)) { ok("unixpc image label parses", 0); return; }
    uint32_t origin = 0, nblocks = 0;
    if (unixpc_slice(&v, 2, &origin, &nblocks, &why)) {
        ok("unixpc image slice 2", 0);
        return;
    }
    const char *err = NULL;
    filsys_t *fs = NULL;
    if (filsys_open_disk(&fs, FILSYS_SVR2, path, 1, 0, 0, 0, NULL, NULL, 0, NULL,
                         0, &err, 2, NULL)) {
        ok("unixpc image filesystem", 0);
        return;
    }
    filsys_statfs_t st;
    filsys_inode_t ip;
    int st_ok = filsys_statfs(fs, &st) == 0;
    int ino_ok = filsys_read_inode(fs, 2, &ip) == 0;
    ok("slice 2 length equals s_fsize", st_ok && st.blocks == nblocks);
    ok("inode 2 is a directory 0x41ff", ino_ok && (ip.mode & 0xffff) == 0x41ff);
    ok("image root has bin", root_has(fs, "bin"));
    ok("image root has etc", root_has(fs, "etc"));
    ok("image root has usr", root_has(fs, "usr"));
    ok("image root has unix", root_has(fs, "unix"));
    ok("image root has UNIX3.51", root_has(fs, "UNIX3.51"));
    filsys_close(fs);
    ok("flat mount of the unixpc image fails",
       filsys_open(&fs, FILSYS_SVR2, path, 1, 0, 0, 0, NULL) != 0);

    /* Its loader, taken out through the track map and written back by
     * disklabel.filsys -b with the image's geometry and slices: the same
     * home block fields 14 to 101 (geometry, flags, slices, reserved-area
     * map) and the same bad-block table and loader blocks. */
    if (v.loader_len == 0) {
        skip("unixpc rebuild with its loader", "the image has no loader");
        return;
    }
    const char *ldr = "test_matrix_unixpc_loader.bin", *re = "test_matrix_unixpc_reload.img";
    uint32_t bpt = v.blocks_per_track, total = v.loader_blk + v.loader_len;
    uint8_t *orig = malloc((size_t)total * 1024);
    fd = open(path, O_RDONLY);
    int got = orig && fd >= 0;
    for (uint32_t b = 0; got && b < total; b++)
        got = pread(fd, orig + (size_t)b * 1024, 1024,
                    ((off_t)(b / bpt) * v.psectrk + 2 * (b % bpt)) * 512) == 1024;
    if (fd >= 0)
        close(fd);
    FILE *lf = got ? fopen(ldr, "wb") : NULL;
    got = lf && fwrite(orig + (size_t)v.loader_blk * 1024, 1024, v.loader_len, lf) == v.loader_len;
    if (lf && fclose(lf))
        got = 0;
    char cmd[1024], out[1024];
    int len = snprintf(cmd, sizeof cmd, "rm -f %s; ./disklabel.filsys -t unixpc -g %u/%u/%u",
                       re, v.cyls, v.heads, v.psectrk);
    for (int i = 1; i < UNIXPC_NSLICE; i++)
        if (v.part_start[i])
            len += snprintf(cmd + len, sizeof cmd - (size_t)len, " -s %d:%ut", i, v.part_start[i]);
    snprintf(cmd + len, sizeof cmd - (size_t)len, " -b %s %s >/dev/null 2>&1; echo rc=$?", ldr, re);
    tool_out(cmd, out, sizeof out);
    got = got && strstr(out, "rc=0");
    uint8_t *mine = malloc((size_t)total * 1024);
    fd = open(re, O_RDONLY);
    for (uint32_t b = 0; got && mine && b < total; b++)
        got = pread(fd, mine + (size_t)b * 1024, 1024,
                    ((off_t)(b / bpt) * v.psectrk + 2 * (b % bpt)) * 512) == 1024;
    if (fd >= 0)
        close(fd);
    /* a real table may list bad sectors; the rebuilt one is empty */
    int bbt_empty = 1;
    for (uint32_t k = 4; got && v.bbt_len && k < 1024; k++)
        bbt_empty &= orig[(size_t)v.bbt_blk * 1024 + k] == 0;
    ok("unixpc image: disklabel.filsys -b rebuilds its home block fields 14-101 and loader",
       got && mine && !memcmp(orig + 14, mine + 14, 88) &&
       !memcmp(orig + (size_t)v.loader_blk * 1024, mine + (size_t)v.loader_blk * 1024,
               (size_t)v.loader_len * 1024));
    ok("unixpc image: and its bad-block table, if empty",
       got && mine && (!v.bbt_len || !bbt_empty ||
                       !memcmp(orig + (size_t)v.bbt_blk * 1024, mine + (size_t)v.bbt_blk * 1024, 1024)));
    free(orig);
    free(mine);
    unlink(ldr);
    unlink(re);
}

/* A blank labelled disk: the volume home block in sector 0, no loader and no
 * bad-block table, the rest zero.  starts[] are slice start tracks. */
static int make_blank_unixpc(const char *path, uint16_t cyls, uint16_t heads,
                             uint16_t psectrk, const uint32_t starts[16]) {
    uint8_t sec[1024];
    vhb_build(sec, cyls, heads, psectrk, 1, starts, NULL);
    memset(sec + 90, 0, 12);          /* no loader, no bad-block table */
    vhb_finish(sec);
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0666);
    if (fd < 0)
        return -1;
    int rc = ftruncate(fd, (off_t)cyls * heads * psectrk * 512) == 0 &&
             pwrite(fd, sec, 1024, 0) == 1024 ? 0 : -1;
    close(fd);
    return rc;
}

/* mkfs, fsck and a write, end to end, through a slice: what a UNIX PC user
 * does with a fresh floppy or hard disk. */
static void unixpc_mkfs_one(const char *what, const char *img, uint16_t cyls,
                            uint16_t heads, uint16_t psectrk,
                            const uint32_t starts[16], int slice) {
    char cmd[512], out[4096], label[160];
    unlink(img);
    if (make_blank_unixpc(img, cyls, heads, psectrk, starts)) {
        snprintf(label, sizeof label, "%s: blank label", what);
        ok(label, 0);
        return;
    }
    snprintf(cmd, sizeof cmd,
             "./mkfs.filsys -v sysvr2 -a 3b1 -B 1024 -S %d %s 2>&1; echo rc=$?", slice, img);
    tool_out(cmd, out, sizeof out);
    snprintf(label, sizeof label, "%s: mkfs -a 3b1 -S %d", what, slice);
    ok(label, strstr(out, "rc=0") != NULL);

    /* the 3B1's mkfs -a defaults (its mkfsdflt and mkfs.c): s_dinfo[0], the
     * gap, 1, or 2 on a floppy; s_dinfo[1], the cylinder, (sectors per track,
     * even) * heads; one inode for every four 1K blocks.  The 68k superblock:
     * s_time at 414. */
    uint16_t gap = unixpc_floppy_geometry(cyls, heads, psectrk) ? 2 : 1;
    {
        filsys_edition_t ed = {0};
        const char *bwhy = NULL;
        uint8_t sb[512];
        ed.fd = open(img, O_RDONLY);
        ed.io = &filsys_io_file;
        int got = ed.fd >= 0 && filsys_label_bind(&ed, slice, &bwhy) == 0 &&
                  ed.io->read(&ed, sb, 512, 512) == 0;
        uint32_t fsize = got ? bo_get32be(sb + 2) : 0;
        snprintf(label, sizeof label, "%s: s_dinfo is the 3B1's (%u, %u), inodes fsize/4",
                 what, gap, (unsigned)((psectrk & ~1u) * heads));
        ok(label, got && bo_get16be(sb + 418) == gap &&
                  bo_get16be(sb + 420) == (uint16_t)((psectrk & ~1u) * heads) &&
                  bo_get16be(sb + 0) == fsize / 64 + 2);
        filsys_io_release(&ed);
        if (ed.fd >= 0)
            close(ed.fd);
    }

    snprintf(cmd, sizeof cmd, "./fsck.filsys -n %s 2>&1", img);
    tool_out(cmd, out, sizeof out);
    char want[32];
    snprintf(want, sizeof want, "(slice %d)", slice);
    snprintf(label, sizeof label, "%s: fsck with no options finds slice %d, clean",
             what, slice);
    ok(label, strstr(out, want) && strstr(out, "errors=0"));

    filsys_t *fs = NULL;
    const char *err = NULL;
    int wrote = 0;
    if (filsys_open_disk(&fs, FILSYS_SVR2, img, 0, 0, 0, 0, NULL, NULL, 0, NULL,
                         1, &err, slice, NULL) == 0) {
        uint32_t fino = 0;
        static const char text[] = "written through the slice map\n";
        wrote = filsys_create(fs, "/hello", 0644, 0, 0, &fino) == 0 &&
                filsys_write(fs, "/hello", text, sizeof text - 1, 0) == (ssize_t)(sizeof text - 1);
        filsys_close(fs);
    }
    snprintf(label, sizeof label, "%s: create and write a file in slice %d", what, slice);
    ok(label, wrote);

    snprintf(cmd, sizeof cmd, "./fsck.filsys -n %s 2>&1", img);
    tool_out(cmd, out, sizeof out);
    snprintf(label, sizeof label, "%s: fsck still clean after the write", what);
    ok(label, strstr(out, "errors=0") != NULL);

    fs = NULL;
    char back[64] = "";
    if (filsys_open_disk(&fs, FILSYS_SVR2, img, 1, 0, 0, 0, NULL, NULL, 0, NULL,
                         1, &err, slice, NULL) == 0) {
        (void)filsys_read(fs, "/hello", back, sizeof back - 1, 0);
        filsys_close(fs);
    }
    snprintf(label, sizeof label, "%s: the file reads back", what);
    ok(label, strncmp(back, "written through the slice map", 29) == 0);
    unlink(img);
}

void unixpc_mkfs_tests(void) {
    uint32_t fst[16] = {0};
    fst[1] = 1;                       /* AT&T's floppy: slice 1 from track 1 */
    unixpc_mkfs_one("floppy 40/2/8", "test_matrix_unixpc_fd.img", 40, 2, 8, fst, 1);
    uint32_t hst[16] = {0};
    hst[1] = 8;
    hst[2] = 40;                      /* swap at 8, the filesystem from 40 */
    unixpc_mkfs_one("disk 32/4/17", "test_matrix_unixpc_hd.img", 32, 4, 17, hst, 2);
}

/* A pattern file of n bytes for disklabel.filsys -b. */
static int boot_file(const char *path, uint32_t n, uint8_t seed) {
    FILE *f = fopen(path, "wb");
    if (!f)
        return -1;
    for (uint32_t i = 0; i < n; i++)
        putc((int)(uint8_t)(i * 7u + seed + (i >> 10)), f);
    return fclose(f);
}

static int boot_byte_ok(const uint8_t *b, uint32_t off, uint32_t n, uint8_t seed) {
    for (uint32_t i = 0; i < n; i++)
        if (b[i] != (uint8_t)((off + i) * 7u + seed + ((off + i) >> 10)))
            return 0;
    return 1;
}

/* disklabel.filsys -b: boot code where each kind of label keeps it.  The
 * UNIX PC loader goes after the bad-block table in whole blocks through the
 * track map (spares skipped) and must end before the first slice; an MBR's
 * code is the first 446 bytes of sector 0 (or a whole boot sector with its
 * signature); 2.11BSD's is sector 0. */
static void boot_code_tests(void) {
    const char *img = "test_matrix_boot.img", *bf = "test_matrix_boot.bin";
    char cmd[512], out[2048];
    struct { const char *args; uint32_t n; int want; const char *what; } c[] = {
        { "-d seagate4051", 23 * 1024 - 100, 1, "seagate4051: a 23K loader from block 2" },
        { "-d seagate4051", 38 * 1024, 1, "seagate4051: a loader to the last block before slice 1" },
        { "-d seagate4051", 38 * 1024 + 1, 0, "seagate4051: one byte more is refused" },
        { "-d FDsl", 27 * 1024, 1, "FDsl: a loader from block 1 up to track 7" },
        { "-d FDnl", 4 * 1024, 0, "FDnl: a 4K loader does not fit before track 1" },
        { "-t mbr -s 1:63:1000", 446, 1, "mbr: 446 bytes of boot code" },
        { "-t mbr -s 1:63:1000", 447, 0, "mbr: 447 bytes refused" },
        { "-t vtoc -g 100/4/17", 300, 1, "vtoc: boot code in the MBR" },
        { "-t bsd211 -s 0:0:2000", 512, 1, "bsd211: a 512-byte boot block in sector 0" },
        { "-t bsd211 -s 0:0:2000", 513, 0, "bsd211: 513 bytes refused" },
    };
    for (size_t k = 0; k < sizeof c / sizeof c[0]; k++) {
        uint8_t seed = (uint8_t)(k * 13 + 1);
        unlink(img);
        int fdi = open(img, O_RDWR | O_CREAT | O_TRUNC, 0666);
        if (fdi >= 0) {
            if (ftruncate(fdi, 40L * 1024 * 1024) != 0) { /* sized by the label */ }
            close(fdi);
        }
        boot_file(bf, c[k].n, seed);
        snprintf(cmd, sizeof cmd, "./disklabel.filsys %s -b %s %s 2>&1; echo rc=$?",
                 c[k].args, bf, img);
        tool_out(cmd, out, sizeof out);
        int wrote = strstr(out, "rc=0") != NULL;
        if (!c[k].want) {
            ok(c[k].what, !wrote);
            continue;
        }
        uint8_t *d = malloc(64 * 1024);
        fdi = open(img, O_RDONLY);
        int good = wrote && d && fdi >= 0 && pread(fdi, d, 64 * 1024, 0) == 64 * 1024;
        if (good && !strncmp(c[k].args, "-d", 2)) {
            filsys_label_t lab;
            const char *why = NULL;
            good = filsys_label_read(fdi, NULL, &lab, &why) == 0 && lab.floppy == (c[k].args[3] == 'F');
            uint32_t spt = lab.sects, bpt = spt / 2, first = bo_get32be(d + 96) ? 2 : 1;
            good = good && bo_get32be(d + 90) == first &&
                   bo_get16be(d + 94) == (c[k].n + 1023) / 1024 &&
                   lab.bootat == first && lab.bootlen == (c[k].n + 1023) / 1024 * 1024;
            for (uint32_t off = 0; good && off < c[k].n; off += 1024) {
                uint32_t blk = first + off / 1024, n = c[k].n - off < 1024 ? c[k].n - off : 1024;
                good = boot_byte_ok(d + ((blk / bpt) * spt + 2 * (blk % bpt)) * 512, off, n, seed);
            }
            good = good && strstr(out, "loader: ");
        } else if (good) {
            good = boot_byte_ok(d, 0, c[k].n, seed);
            if (strstr(c[k].args, "mbr") || strstr(c[k].args, "vtoc"))
                good = good && bo_get16le(d + 510) == 0xAA55 && d[446 + 4] == 99;
        }
        if (fdi >= 0)
            close(fdi);
        free(d);
        ok(c[k].what, good);
    }
    /* a whole boot sector with its signature: its code, the label's table */
    unlink(img);
    boot_file(bf, 512, 5);
    {
        FILE *f = fopen(bf, "r+b");
        if (f) { fseek(f, 510, SEEK_SET); putc(0x55, f); putc(0xAA, f); fclose(f); }
    }
    ok("mbr: the image is a megabyte", set_size(img, 1048576) == 0);
    snprintf(cmd, sizeof cmd, "./disklabel.filsys -t mbr -s 1:63:1000 -b %s %s "
             ">/dev/null 2>&1; echo rc=$?", bf, img);
    tool_out(cmd, out, sizeof out);
    uint8_t d[512];
    int fdi = open(img, O_RDONLY);
    int good = strstr(out, "rc=0") && fdi >= 0 && pread(fdi, d, 512, 0) == 512 &&
               boot_byte_ok(d, 0, 446, 5) && bo_get32le(d + 446 + 8) == 63 && d[510] == 0x55;
    if (fdi >= 0)
        close(fdi);
    ok("mbr: a 512-byte boot sector gives its code, and the label its table", good);
    /* the boot code survives a relabel without -b, and -b needs -t or -d */
    snprintf(cmd, sizeof cmd, "./disklabel.filsys -t mbr -s 1:63:1500 %s >/dev/null 2>&1; "
             "./disklabel.filsys -b %s %s 2>&1; echo rc=$?", img, bf, img);
    tool_out(cmd, out, sizeof out);
    fdi = open(img, O_RDONLY);
    good = fdi >= 0 && pread(fdi, d, 512, 0) == 512 && boot_byte_ok(d, 0, 446, 5) &&
           bo_get32le(d + 446 + 12) == 1500;
    if (fdi >= 0)
        close(fdi);
    ok("mbr: a relabel without -b keeps the boot code", good);
    ok("-b without -t or -d is refused", strstr(out, "need -t or -d") && strstr(out, "rc=1"));
    unlink(img);
    unlink(bf);

    /* 2.11BSD: a relabel keeps the drive's type, names and data, as the
     * real RP06 root disk of prebsd showed: d_npartitions is the last
     * partition used plus one, d_secperunit the geometry's sectors though
     * the image is shorter, and the image keeps its length. */
    ok("bsd211: the image is shorter than its geometry", set_size(img, 3950 * 512) == 0);
    snprintf(cmd, sizeof cmd, "./disklabel.filsys -t bsd211 -g 100/4/10 "
             "-s 0:0:3000:5 -s 1:3000:900:1 %s >/dev/null 2>&1; echo rc=$?", img);
    tool_out(cmd, out, sizeof out);
    fdi = open(img, O_RDWR);
    uint8_t l[512];
    good = strstr(out, "rc=0") && fdi >= 0 && pread(fdi, l, 512, 512) == 512 &&
           bo_get16le(l + 114) == 2 && bo_get32me(l + 48) == 4000;
    if (good) {                            /* a drive's own fields */
        l[4] = 2;
        memcpy(l + 6, "RD54\0\0", 6);
        memcpy(l + 22, "DEFAULT", 7);
        bo_put16le(l + 58, 3600);
        bo_put16le(l + 60, 1);
        good = pwrite(fdi, l, 512, 512) == 512;
    }
    if (fdi >= 0)
        close(fdi);
    ok("bsd211: d_npartitions to the last partition, d_secperunit the geometry's", good);
    snprintf(cmd, sizeof cmd, "./disklabel.filsys -t bsd211 -g 100/4/10 -s 0:0:3500:5 %s "
             ">/dev/null 2>&1; echo rc=$?", img);
    tool_out(cmd, out, sizeof out);
    struct stat st;
    fdi = open(img, O_RDONLY);
    good = strstr(out, "rc=0") && fdi >= 0 && pread(fdi, l, 512, 512) == 512 &&
           fstat(fdi, &st) == 0 && st.st_size == 3950 * 512 &&
           l[4] == 2 && !memcmp(l + 6, "RD54", 4) && !memcmp(l + 22, "DEFAULT", 7) &&
           bo_get16le(l + 58) == 3600 && bo_get16le(l + 60) == 1 &&
           bo_get16le(l + 114) == 1 && bo_get32me(l + 120) == 3500 && bo_get32me(l + 124) == 0;
    uint16_t x = 0;
    for (int i = 0; i < 120 + 12; i += 2)
        x ^= bo_get16le(l + i);
    if (fdi >= 0)
        close(fdi);
    ok("bsd211: a relabel keeps the drive's type, names and data, and the image's length",
       good && x == 0);
    unlink(img);
}

/* UNIX PC floppies, made as iv(1M) and fdfmt make them: a description of
 * type FD (usr/lib/iv FDnl, FD10nl, FD18nl, FD19nl) gives 40 cylinders, one or
 * two heads, 8 or 10 sectors, the name "Floppy", no density flag, and slice 1
 * from track 1; fdfmt then runs mkfs on slice 1, which takes a gap of 2.  So
 * disklabel.filsys -t unixpc with a floppy's geometry and no slice, then
 * mkfs -S 1; the floppy is then found and checked with no options. */
void unixpc_floppy_tests(void) {
    static const struct { uint16_t heads, sects; } fd[] = { {2, 8}, {2, 10}, {1, 8}, {1, 10} };
    const char *img = "test_matrix_unixpc_fdiv.img";
    char cmd[512], out[4096], what[160];
    for (size_t k = 0; k < sizeof fd / sizeof fd[0]; k++) {
        uint32_t secs = 40u * fd[k].heads * fd[k].sects;
        unlink(img);
        int fdi = open(img, O_RDWR | O_CREAT | O_TRUNC, 0666);
        int sized = fdi >= 0 && ftruncate(fdi, (off_t)secs * 512) == 0;
        if (fdi >= 0)
            close(fdi);
        snprintf(cmd, sizeof cmd,
                 "./disklabel.filsys -t unixpc -g 40/%u/%u %s >/dev/null 2>&1 && "
                 "./mkfs.filsys -v sysvr2 -a 68k -B 1024 -S 1 %s >/dev/null 2>&1; echo rc=$?",
                 fd[k].heads, fd[k].sects, img, img);
        tool_out(cmd, out, sizeof out);
        int made = sized && strstr(out, "rc=0") != NULL;

        uint8_t vhb[1024], sb[512];
        fdi = open(img, O_RDONLY);
        int rd = fdi >= 0 && pread(fdi, vhb, sizeof vhb, 0) == (ssize_t)sizeof vhb &&
                 pread(fdi, sb, sizeof sb, (off_t)fd[k].sects * 512 + 512) == (ssize_t)sizeof sb;
        filsys_label_t lab;
        const char *why = NULL;
        int isfd = fdi >= 0 && filsys_label_read(fdi, NULL, &lab, &why) == 0 && lab.floppy;
        if (fdi >= 0)
            close(fdi);
        uint32_t blocks = (40u * fd[k].heads - 1) * fd[k].sects / 2;   /* track 1 on, 1K */
        snprintf(what, sizeof what, "floppy 40/%u/%u: iv's label (Floppy, no density "
                 "flag, slice 1 from track 1) and mkfs -S 1 (gap 2, %u blocks)",
                 fd[k].heads, fd[k].sects, blocks);
        ok(what, made && rd && isfd && !memcmp(vhb + 8, "Floppy", 6) && vhb[22] == 0x08 &&
                 bo_get32be(vhb + 30) == 1 && bo_get32be(vhb + 34) == 0 &&
                 bo_get32be(sb + 496) == 0xfd187e20u && bo_get32be(sb + 2) == blocks &&
                 bo_get16be(sb + 418) == 2 && bo_get16be(sb + 420) == fd[k].sects * fd[k].heads);

        snprintf(cmd, sizeof cmd, "./findfs.filsys %s 2>&1; ./fsck.filsys -n %s 2>&1", img, img);
        tool_out(cmd, out, sizeof out);
        snprintf(what, sizeof what, "floppy 40/%u/%u: found and checked with no options",
                 fd[k].heads, fd[k].sects);
        ok(what, strstr(out, "unixpc disk label (floppy)") && strstr(out, "slice 1") &&
                 strstr(out, "(slice 1)") && strstr(out, "errors=0"));
    }
    /* Every description iv ships, by disklabel.filsys -d: the home block iv
     * writes (its name, NEWPARTTAB and the density flags, an empty bad-block
     * table at block 1 on a 17-sector disk) read back as that description
     * or its twin; and on the floppies and one Winchester, mkfs -S in the
     * last slice and fsck with no options. */
    for (int i = 0; i < (int)(sizeof unixpc_iv / sizeof unixpc_iv[0]); i++) {
        const unixpc_iv_t *d = &unixpc_iv[i];
        int last = d->start[2] ? 3 : d->start[1] ? 2 : 1;
        int full = d->floppy || !strcmp(d->desc, "miniscribe3212");
        unlink(img);
        snprintf(cmd, sizeof cmd, "./disklabel.filsys -d %s %s 2>&1", d->desc, img);
        tool_out(cmd, out, sizeof out);
        last_line(out);
        uint8_t vhb[1024], bbt[1024];
        int fdi = open(img, O_RDONLY);
        int rd = fdi >= 0 && pread(fdi, vhb, sizeof vhb, 0) == (ssize_t)sizeof vhb &&
                 pread(fdi, bbt, sizeof bbt, 1024) == (ssize_t)sizeof bbt;
        struct stat st;
        int sized = fdi >= 0 && fstat(fdi, &st) == 0 &&
                    st.st_size == (off_t)d->cyls * d->heads * d->sects * 512;
        if (fdi >= 0)
            close(fdi);
        const unixpc_iv_t *twin = NULL;
        for (int k = 0; k < (int)(sizeof unixpc_iv / sizeof unixpc_iv[0]); k++) {
            char want[64];
            snprintf(want, sizeof want, "-d %s ", unixpc_iv[k].desc);
            if (strstr(out, want))
                twin = &unixpc_iv[k];
        }
        int bbt_ok = d->bbt ? bo_get32be(vhb + 96) == 1 && bo_get16be(vhb + 100) == 1 &&
                              bo_get32be(bbt) == 0xffffffffu && bo_get32be(bbt + 8) == 0
                            : bo_get16be(vhb + 100) == 0;
        snprintf(what, sizeof what, "iv %s: -d writes its home block and reads back as it", d->desc);
        ok(what, rd && sized && !memcmp(vhb + 8, d->name, strlen(d->name)) &&
                 vhb[22] == (0x08 | d->flags) && bo_get16be(vhb + 14) == d->cyls &&
                 bo_get32be(vhb + 30) == d->start[0] && bo_get32be(vhb + 34) == d->start[1] &&
                 bbt_ok && twin && twin->cyls == d->cyls && twin->heads == d->heads &&
                 twin->sects == d->sects && !strcmp(twin->name, d->name) &&
                 !memcmp(twin->start, d->start, sizeof d->start) && twin->bbt == d->bbt);
        if (!full)
            continue;
        snprintf(cmd, sizeof cmd,
                 "./mkfs.filsys -v sysvr2 -a 68k -B 1024 -S %d %s >/dev/null 2>&1 && "
                 "./fsck.filsys -n %s 2>&1; echo rc=$?", last, img, img);
        tool_out(cmd, out, sizeof out);
        snprintf(what, sizeof what, "iv %s: mkfs -S %d, fsck with no options clean", d->desc, last);
        ok(what, strstr(out, "errors=0") && strstr(out, "rc=0"));
    }
    unlink(img);

    /* a Winchester is not a floppy */
    snprintf(cmd, sizeof cmd, "./disklabel.filsys -t unixpc -g 32/4/17 -s 1:8t %s 2>&1", img);
    unlink(img);
    int fdi = open(img, O_RDWR | O_CREAT | O_TRUNC, 0666);
    if (fdi >= 0) {
        if (ftruncate(fdi, 32L * 4 * 17 * 512) != 0) { close(fdi); fdi = -1; }
        else close(fdi);
    }
    tool_out(cmd, out, sizeof out);
    fdi = open(img, O_RDONLY);
    filsys_label_t lab;
    const char *why = NULL;
    uint8_t vhb[16];
    ok("a 17-sector Winchester label is not a floppy, not named Floppy, and has iv's "
       "empty bad-block table at block 1",
       fdi >= 0 && filsys_label_read(fdi, NULL, &lab, &why) == 0 && !lab.floppy &&
       pread(fdi, vhb, sizeof vhb, 0) == (ssize_t)sizeof vhb && memcmp(vhb + 8, "Floppy", 6) &&
       bo_get32be(vhb) == UNIXPC_MAGIC);
    uint8_t h[1024], b[8];
    ok("  ... the table: one block at block 1, checksum word -1, no cells",
       fdi >= 0 && pread(fdi, h, sizeof h, 0) == (ssize_t)sizeof h &&
       pread(fdi, b, sizeof b, 1024) == (ssize_t)sizeof b &&
       bo_get32be(h + 96) == 1 && bo_get16be(h + 100) == 1 &&
       bo_get32be(b) == 0xffffffffu && bo_get32be(b + 4) == 0);
    if (fdi >= 0)
        close(fdi);
    unlink(img);
    boot_code_tests();
}
