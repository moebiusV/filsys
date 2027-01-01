/* fuzz/filsys-fuzz-seeds.c - a seed corpus for the two fuzz targets.
 *
 *     filsys-fuzz-seeds READDIR WRITEDIR
 *
 * A small volume of every edition, and of the forms of the ones with several,
 * with files, directories, links and indirect blocks in it; and a volume under
 * each kind of disk label.  READDIR gets them as filsys-fuzz takes them,
 * WRITEDIR with a program of operations in front for filsys-fuzz-write.
 *
 * SPDX-License-Identifier: ISC
 */
#include <config.h>
#include "stage.h"
#include "filsys_ops.h"
#include "byteorder.h"
#include "pdp7fs.h"

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

enum { SEED_MAX = 262144 - 64 };    /* -max_len, less the operations */

/* One of every operation, and two more writes. */
static const uint8_t program[64] = {
    0, 7, 0, 0,   1, 7, 4, 3,   3, 9, 0, 0,   0, 10, 0, 0,
    1, 2, 6, 7,   2, 2, 0, 4,   6, 1, 8, 0,   7, 3, 4, 0,
    8, 7, 0, 0,   9, 6, 0, 0,   10, 2, 3, 0,  11, 2, 0, 1,
    5, 3, 0, 0,   4, 9, 0, 0,   13, 2, 0, 0,  1, 3, 5, 8,
};

/* Write image `path` as the seed NAME in both directories: from its first
 * nonzero sector to its last nonzero byte, as much as a seed may hold. */
static int keep(const char *path, const char *readdir, const char *writedir,
                const char *name) {
    struct stat sb;
    int fd = open(path, O_RDONLY);
    if (fd < 0 || fstat(fd, &sb))
        return -1;
    size_t n = (size_t)sb.st_size;
    uint8_t *all = calloc(1, n + 1), *out = calloc(1, SEED_MAX);
    if (!all || !out || pread(fd, all, n, 0) != (ssize_t)n)
        return -1;
    close(fd);
    size_t lo = 0, hi = n;
    while (lo < n && !all[lo])
        lo++;
    lo -= lo % 512;
    while (hi > lo && !all[hi - 1])
        hi--;
    size_t head = 0;
    if (lo) {
        memcpy(out, "FZAT", 4);
        bo_put32le(out + 4, (uint32_t)lo);
        head = 8;
    }
    size_t take = hi - lo;
    if (take < 512)
        take = 512;
    if (take > SEED_MAX - head) {
        /* the PDP-7's free blocks and UFS's spare superblocks run on so far;
         * any other seed cut short would not be the volume it is named for */
        if (strcmp(name, "pdp7") && strncmp(name, "ufs", 3)) {
            free(all);
            free(out);
            return -1;
        }
        take = SEED_MAX - head;
    }
    take += take & 1;               /* even: the harness pads it */
    memcpy(out + head, all + lo, take < n - lo ? take : n - lo);
    const char *dirs[2] = { readdir, writedir };
    int bad = 0;
    for (int i = 0; i < 2; i++) {
        char to[FUZZ_PATH];
        snprintf(to, sizeof to, "%s/%s", dirs[i], name);
        FILE *f = fopen(to, "wb");
        if (!f)
            return -1;
        if (i)
            bad |= fwrite(program, 1, sizeof program, f) != sizeof program;
        bad |= fwrite(out, 1, head + take, f) != head + take;
        bad |= fclose(f) != 0;
    }
    free(all);
    free(out);
    return bad ? -1 : 0;
}

static void populate(filsys_t *fs) {
    static uint8_t data[1 << 17];
    memset(data, 'd', sizeof data);
    filsys_stat_t st;
    size_t bs = 512;
    if (!filsys_stat_ino(fs, filsys_rootino(fs), &st) && st.blksize)
        bs = st.blksize;
    size_t big = 14 * bs;           /* past every format's direct blocks */
    if (big > sizeof data)
        big = sizeof data;
    (void)filsys_mkdir(fs, "/d", 0755, 0, 0);
    (void)filsys_mkdir(fs, "/d/d2", 0755, 0, 0);
    (void)filsys_create(fs, "/d/f", 0644, 0, 0, NULL);
    (void)filsys_write(fs, "/d/f", data, 100, 0);
    (void)filsys_create(fs, "/big", 0644, 0, 0, NULL);
    (void)filsys_write(fs, "/big", data, big, 0);
    (void)filsys_create(fs, "/small", 0644, 0, 0, NULL);
    (void)filsys_write(fs, "/small", data, 3, (off_t)(20 * bs));   /* a hole */
    (void)filsys_link(fs, "/d/f", "/hard");
    (void)filsys_symlink(fs, "d/f", "/sym");
    (void)filsys_mknod(fs, "/dev", S_IFCHR | 0600, 0x0102, 0, 0);
}

/* A volume of `edition` in `path` at byte `base`, `blocks` of its own size. */
static int volume(const char *path, int edition, uint64_t base, uint32_t blocks,
                  const filsys_mkfs_opts_t *how) {
    filsys_desc_t desc = filsys_getformat(edition);
    int fd = open(path, O_RDWR | O_CREAT, 0600);
    if (fd < 0)
        return -1;
    uint64_t size = edition == FILSYS_PDP7
                        ? (uint64_t)2 * P7_NBLOCKS * desc.word->block_bytes
                        : (uint64_t)blocks * desc.bsize;
    struct stat sb;
    if (fstat(fd, &sb) ||
        ((uint64_t)sb.st_size < base + size && ftruncate(fd, (off_t)(base + size)))) {
        close(fd);
        return -1;
    }
    filsys_mkfs_opts_t opts = *how;
    opts.blocks = edition == FILSYS_PDP7 ? 0 : blocks;
    uint64_t written = 0;
    const char *why = NULL;
    int rc = filsys_mkfs(edition, &filsys_io_file, fd, base, &opts, &written, &why);
    close(fd);
    return rc;
}

static const struct {
    const char *name;
    int edition;
    const char *arch;
    int flavor;
} forms[] = {
    { "pdp7", FILSYS_PDP7, NULL, 0 },       { "v1", FILSYS_V1, NULL, 0 },
    { "v6", FILSYS_V6, NULL, 0 },           { "v7", FILSYS_V7, NULL, 0 },
    { "v7-68k", FILSYS_V7, "68k", 0 },      { "v8", FILSYS_V8, NULL, 0 },
    { "v9", FILSYS_V9, NULL, 0 },           { "v10", FILSYS_V10, NULL, 0 },
    { "vax32", FILSYS_32V, NULL, 0 },       { "coherent", FILSYS_COHERENT, NULL, 0 },
    { "xenix", FILSYS_XENIX, NULL, 0 },     { "bsd41", FILSYS_BSD41, NULL, 0 },
    { "bsd29", FILSYS_BSD29, NULL, 0 },     { "bsd211", FILSYS_BSD211, NULL, 0 },
    { "retrobsd", FILSYS_RETROBSD, NULL, 0 },
    { "sysiii", FILSYS_SYSIII, NULL, 0 },   { "sysvr2", FILSYS_SVR2, NULL, 0 },
    { "sysvr2-68k", FILSYS_SVR2, "68k", 0 },{ "sysvr4", FILSYS_SVR4, NULL, 0 },
    { "ufs1", FILSYS_UFS1, NULL, 0 },
    { "ufs1-44bsd", FILSYS_UFS1, NULL, FILSYS_FLAVOR_44BSD },
    { "ufs1-netbsd", FILSYS_UFS1, NULL, FILSYS_FLAVOR_NETBSD },
    { "ufs1-freebsd", FILSYS_UFS1, NULL, FILSYS_FLAVOR_FREEBSD },
    { "ufs1-freebsd22", FILSYS_UFS1, NULL, FILSYS_FLAVOR_FREEBSD22 },
    { "ufs1-nextstep", FILSYS_UFS1, NULL, FILSYS_FLAVOR_NEXTSTEP },
    { "ufs2", FILSYS_UFS2, NULL, 0 },
    { "ufs2-freebsd", FILSYS_UFS2, NULL, FILSYS_FLAVOR_FREEBSD },
};

static const char *const labels[] = {
    "unixpc", "3b2", "smi", "bsd211", "next", "vtoc", "solaris", "freebsd",
    "dragonfly", "openbsd", "netbsd", "bsd", "mbr",
};

int main(int argc, char **argv) {
    if (argc != 3) {
        fprintf(stderr, "usage: filsys-fuzz-seeds readdir writedir\n");
        return 2;
    }
    (void)mkdir(argv[1], 0700);
    (void)mkdir(argv[2], 0700);
    char path[FUZZ_PATH];
    snprintf(path, sizeof path, "%s/.image", argv[2]);
    int failed = 0;

    for (size_t i = 0; i < sizeof forms / sizeof forms[0]; i++) {
        filsys_mkfs_opts_t opts = { .arch = forms[i].arch, .flavor = forms[i].flavor };
        int made = -1;
        /* the smallest that will be made; UFS in small blocks if it may */
        for (uint32_t blocks = 16; made && blocks <= 4096; blocks *= 2) {
            opts.bsize = filsys_getformat(forms[i].edition).is_ufs ? 4096 : 0;
            unlink(path);
            made = volume(path, forms[i].edition, 0, blocks, &opts);
            if (made && opts.bsize) {
                opts.bsize = 0;
                unlink(path);
                made = volume(path, forms[i].edition, 0, blocks, &opts);
            }
        }
        filsys_t *fs = NULL;
        const char *why = NULL;
        if (!made && !filsys_open_arch(&fs, forms[i].edition, path, 0, 0, 0, 0, NULL,
                                       forms[i].arch, 0, NULL, 1, &why)) {
            populate(fs);
            made = filsys_close(fs);
        } else {
            made = -1;
        }
        if (made || keep(path, argv[1], argv[2], forms[i].name)) {
            fprintf(stderr, "no seed: %s%s%s\n", forms[i].name, why ? ": " : "",
                    why ? why : "");
            failed++;
        }
    }

    /* A 1 MiB disk with one slice holding a small V7 volume, under each label. */
    for (size_t i = 0; i < sizeof labels / sizeof labels[0]; i++) {
        int rc = -1;
        const char *why = NULL;
        for (int slice = 0; rc && slice < 2; slice++) {
            unlink(path);
            filsys_mkfs_opts_t opts = { 0 };
            if (volume(path, FILSYS_V7, 128 * 512, 256, &opts) ||
                truncate(path, 2048 * 512))
                break;
            filsys_label_t t = { .cyls = 16, .heads = 4, .sects = 32,
                                 .mask = 1 << slice, .active = 0 };
            t.start[slice] = 128;
            t.size[slice] = 256;
            int fd = open(path, O_RDWR);
            if (fd < 0)
                break;
            rc = filsys_label_write(fd, labels[i], &t, &why);
            close(fd);
        }
        char name[64];
        snprintf(name, sizeof name, "label-%s", labels[i]);
        if (rc || keep(path, argv[1], argv[2], name)) {
            fprintf(stderr, "no seed: %s%s%s\n", name, why ? ": " : "", why ? why : "");
            failed++;
        }
    }
    unlink(path);
    return failed != 0;
}
