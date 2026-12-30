/* Copyright (C) 2026 David Walther */
/* SPDX-License-Identifier: ISC */
/* mkfs.filsys.c - create a Research Unix (PDP-7 through 32V) filesystem in a
 * disk image.
 *
 * Usage:
 *     mkfs.filsys [-v <pdp7|v1|v6|v7|vax32|coherent|xenix|bsd29|bsd211>] [-o block] [-b boot]
 *                 [-m m] [-n n] image [blocks]
 *
 * Builds a fresh filesystem: a superblock, a zeroed i-list, a free-block list,
 * and an empty root directory.  The image is opened (created if missing) and
 * grown to the filesystem size.  -o places the filesystem at a block offset
 * within the image (for multi-partition images); without it the filesystem
 * starts at block 0.
 *
 * -v names the edition and is required.  Several editions are one on-disk
 * format: 1, 2 and 3 are byte-identical (bitmap allocator, 10-byte dirents,
 * root inode 41); 4, 5 and 6 are byte-identical (the V6 format); vax32 (32v,
 * 32) is 32V, V7 recompiled for the VAX with little-endian 32-bit fields.  0 is the
 * word-addressed PDP-7.  coherent is the Mark Williams Coherent format:
 * middle-endian V7 with a 64-entry free cache and s_m/s_n/s_unique; -m/-n set
 * the interleave factors (s_m/s_n, default 1/1).
 *
 * Block layout (block 0 is the start of the filesystem):
 *     block 0    boot block (written by -b, else left alone)
 *     block 1    superblock
 *     block 2..  i-list, then data
 * -b takes a PDP-11 a.out (V7 magic 0407) and writes its text+data as block 0.
 *
 * Sizes default to the image's own size, or `blocks` when given.
 *
 * This file is argument parsing plus a call to filsys_mkfs() (filsys_mkfs.c);
 * the layout knowledge lives in the library.
 */
#include <config.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <sys/stat.h>
#include <stdarg.h>

#include "filsys_sandbox.h"
#include "filsys.h"
#include "filsys_ops.h"
#include "v7fs.h"
#include "pdp7fs.h"
#include "badblocks_list.h"
#include "filsys_getopt.h"

static const char *prog = "mkfs.filsys";

enum { A_MAGIC1 = 0407 };  /* V7 normal a.out magic (boot block) */

static int fd;

static void die(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    exit(1);
}

/* A block device can't be resized (ftruncate returns EINVAL); its size is fixed
 * by the device itself.  Only grow a regular-file image. */
static int image_is_regular(void)
{
    struct stat st;
    return fstat(fd, &st) == 0 && S_ISREG(st.st_mode);
}

/* Open the image read-write.  A block (or character) device -- and an existing
 * regular file -- opens directly; only a missing path is created as a regular
 * file.  The device is never truncated: its size is fixed by the device, and
 * O_TRUNC on one is at best ignored and at worst rejected. */
static int open_image(const char *path)
{
    int f = open(path, O_RDWR);
    if (f < 0 && errno == ENOENT)
        f = open(path, O_RDWR | O_CREAT, 0666);
    return f;
}

/* Read a PDP-11 a.out (V7 magic 0407) boot program into `buf` (at least
 * V7_BSIZE bytes, zero-filled).  Returns 0, or exits on a bad boot file. */
static int read_boot(const char *path, uint8_t *buf)
{
    uint8_t hdr[16];
    int f = open(path, O_RDONLY);
    if (f < 0)
        die("%s: cannot open boot: %s\n", path, strerror(errno));
    if (read(f, hdr, sizeof hdr) != (ssize_t)sizeof hdr)
        die("%s: short boot header\n", path);
    uint16_t magic = bo_get16le(hdr + 0);
    uint16_t text  = bo_get16le(hdr + 2);
    uint16_t data  = bo_get16le(hdr + 4);
    if (magic != A_MAGIC1)
        die("%s: bad boot magic 0%o (want 0%o)\n", path, magic, A_MAGIC1);
    uint32_t c = (uint32_t)text + data;
    if (c > V7_BSIZE)
        die("%s: boot too big (%u > %d bytes)\n", path, c, V7_BSIZE);
    memset(buf, 0, V7_MAXBSIZE);
    if (read(f, buf, c) != (ssize_t)c)
        die("%s: short boot\n", path);
    close(f);
    return 0;
}

/* Open (or create) the image, then work out the filesystem size in blocks: an
 * explicit `blocks` argument, else the image's own size, else a default. */
static filsys_bno_t resolve_blocks(const char *path, uint64_t base, uint32_t bsize,
                               filsys_bno_t blocks)
{
    fd = open_image(path);
    if (fd < 0)
        die("%s: cannot open/create: %s\n", path, strerror(errno));

    if (blocks == 0) {
        uint64_t sz = 0;
        if (filsys_dev_size(fd, &sz) == 0 && sz >= base + bsize)
            blocks = (uint32_t)((sz - base) / bsize);
        if (blocks < 16)
            blocks = 4000;      /* small usable volume */
    }

    /* A file grows to the size asked; a device cannot, and writes past its
     * end would be lost. */
    struct stat st;
    uint64_t dsize = 0;
    if (fstat(fd, &st) == 0 && !S_ISREG(st.st_mode) &&
        filsys_dev_size(fd, &dsize) == 0 &&
        (base > dsize || (uint64_t)blocks * bsize > dsize - base))
        die("%s: %llu blocks of %u bytes do not fit on the device\n", path,
            blocks, bsize);
    return blocks;
}

/* Parse a -g geometry spec ("blocksize=4096,freemap=bitmap,byteorder=be") into
 * a filsys_geom_t.  Returns 0, or -1 with *errmsg set.  byteorder is strdup'd
 * (mkfs is one-shot; the process owns it until exit). */
static int parse_geom(const char *spec, filsys_geom_t *g, const char **errmsg)
{
    static char msgbuf[128];
    *errmsg = NULL;
    char *s = strdup(spec);
    if (!s)
        return -1;
    char *save = NULL;
    for (char *tok = strtok_r(s, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
        if (!strncmp(tok, "blocksize=", 10)) {
            char *end = NULL;
            g->blocksize = (uint32_t)strtoul(tok + 10, &end, 0);
            if (!end || *end) {
                snprintf(msgbuf, sizeof msgbuf, "bad blocksize '%s'", tok + 10);
                *errmsg = msgbuf;
                free(s);
                return -1;
            }
        } else if (!strncmp(tok, "freemap=", 8)) {
            if (!strcmp(tok + 8, "list"))       g->freemap = FILSYS_FREEMAP_LIST;
            else if (!strcmp(tok + 8, "bitmap")) g->freemap = FILSYS_FREEMAP_BITMAP;
            else if (!strcmp(tok + 8, "bigmap")) g->freemap = FILSYS_FREEMAP_BIGMAP;
            else {
                snprintf(msgbuf, sizeof msgbuf, "bad freemap '%s'", tok + 8);
                *errmsg = msgbuf;
                free(s);
                return -1;
            }
        } else if (!strncmp(tok, "byteorder=", 10)) {
            g->byteorder = strdup(tok + 10);
        } else {
            snprintf(msgbuf, sizeof msgbuf, "unknown geometry '%s'", tok);
            *errmsg = msgbuf;
            free(s);
            return -1;
        }
    }
    free(s);
    return 0;
}

/* A whole number (decimal, 0x hex or 0 octal) up to `max`, or exit: a size
 * cut short or half read would make another filesystem than the one asked. */
static uint64_t number(const char *what, const char *s, uint64_t max) {
    char *end = NULL;
    errno = 0;
    unsigned long long v = *s >= '0' && *s <= '9' ? strtoull(s, &end, 0) : 0;
    if (!end || *end || errno || v > max) {
        fprintf(stderr, "%s: bad %s '%s'\n", prog, what, s);
        exit(1);
    }
    return v;
}

/* The flavour of the BSD this program runs on, for a UFS volume made without
 * -T; anywhere else OpenBSD's (0 stands for that).  DragonFly keeps FreeBSD 4.5's
 * form, and has no UFS2. */
static int host_flavor(int edition) {
#if defined(__FreeBSD__) || defined(__FreeBSD_kernel__)
    (void)edition;
    return FILSYS_FLAVOR_FREEBSD;
#elif defined(__NetBSD__)
    (void)edition;
    return FILSYS_FLAVOR_NETBSD;
#elif defined(__OpenBSD__)
    (void)edition;
    return FILSYS_FLAVOR_OPENBSD;
#elif defined(__DragonFly__)
    return edition == FILSYS_UFS1 ? FILSYS_FLAVOR_FREEBSD45 : 0;
#else
    (void)edition;
    return 0;
#endif
}

static int run(int argc, char **argv, uint8_t *sboot, uint8_t *boot, filsys_edition_t *ed, filsys_label_t *lab, filsys_mkfs_opts_t *sopts, filsys_mkfs_opts_t *opts) {
    /* newfs_unixfs, when built into OpenBSD. */
    const char *slash = strrchr(argv[0], '/');
    prog = slash ? slash + 1 : argv[0];

    const char *path;
    const char *bootfile = NULL;
    filsys_bno_t blocks = 0;
    uint64_t offblock = 0;
    int edition = -1;   /* no default: the version must be named explicitly */
    const char *packing = NULL;   /* PDP-7 word container codec */
    const char *arch = NULL;      /* CPU arch: overrides the edition's byte order */
    uint32_t user_bsize = 0;      /* -B: System V logical block size (512/1024/2048) */
    const char *geom_spec = NULL; /* -g: V8-family blocksize/freemap/byteorder */
    uint16_t m = 0, n = 0;        /* interleave (s_m/s_n); 0: the edition's default */
    int slice = FILSYS_SLICE_NONE; /* -S: a slice of a labelled disk */
    const char *label = NULL;      /* -L: its kind of label, or NULL: found */
    const char *badfile = NULL;   /* -l: a list of bad blocks */
    int scan = 0;                 /* -c: read every block, add the unreadable */
    int off_set = 0;
    int flavor = 0;               /* -T: whose newfs to imitate */
    int c;
    subgetopt l = SUBGETOPT_ZERO;
    char const *const *args = (char const *const *)argv;
    char const *operand[2] = {NULL, NULL};   /* image, block count */
    int noperand = 0;

    while ((c = filsys_getopt(argc, args, ":v:o:b:m:n:P:a:B:g:S:L:l:T:c",
                              &l, operand, 2, &noperand)) != -1) {
        switch (c) {
        case 'v':
            edition = filsys_parse_edition(prog, l.arg);
            if (edition < 0)
                return 1;
            break;
        case 'o':
            offblock = number("offset", l.arg, INT64_MAX / V7_MAXBSIZE);
            off_set = 1;
            break;
        case 'L': label = l.arg; break;
        case 'S': {
            char *end = NULL;
            long v = strtol(l.arg, &end, 10);
            if (end == l.arg || *end || v < 0 || v >= FILSYS_NSLICE) {
                fprintf(stderr, "%s: bad slice '%s'\n", prog, l.arg);
                return 1;
            }
            slice = (int)v;
            break;
        }
        case 'b': bootfile = l.arg; break;
        case 'm': m = (uint16_t)number("-m", l.arg, UINT16_MAX); break;
        case 'n': n = (uint16_t)number("-n", l.arg, UINT16_MAX); break;
        case 'P': packing = l.arg; break;
        case 'a': arch = l.arg; break;
        case 'B': user_bsize = (uint32_t)number("block size", l.arg, UINT32_MAX); break;
        case 'g': geom_spec = l.arg; break;
        case 'l': badfile = l.arg; break;
        case 'c': scan = 1; break;
        case 'T':
            if (!strcmp(l.arg, "44bsd")) flavor = FILSYS_FLAVOR_44BSD;
            else if (!strcmp(l.arg, "openbsd")) flavor = FILSYS_FLAVOR_OPENBSD;
            else if (!strcmp(l.arg, "netbsd")) flavor = FILSYS_FLAVOR_NETBSD;
            else if (!strcmp(l.arg, "freebsd")) flavor = FILSYS_FLAVOR_FREEBSD;
            else if (!strcmp(l.arg, "freebsd22")) flavor = FILSYS_FLAVOR_FREEBSD22;
            else if (!strcmp(l.arg, "freebsd45")) flavor = FILSYS_FLAVOR_FREEBSD45;
            else if (!strcmp(l.arg, "nextstep")) flavor = FILSYS_FLAVOR_NEXTSTEP;
            else {
                fprintf(stderr, "%s: -T is 44bsd, openbsd, netbsd, freebsd, freebsd22, freebsd45 or nextstep, not '%s'\n", prog, l.arg);
                return 1;
            }
            break;
        default:
            filsys_badopt(prog, c, &l);
            fprintf(stderr, "usage: %s -v <edition> [-o block | -S slice [-L label]] [-P packing] [-a arch] [-B bsize] [-g geom] [-l badlist] [-T 44bsd|openbsd|netbsd|freebsd|freebsd22|freebsd45|nextstep] [-c] [-b boot] [-m m] [-n n] image [blocks]\n"
                            "  editions: %s\n", prog, filsys_editions_usage());
            return 1;
        }
    }
    if (noperand == 0) {
        fprintf(stderr, "usage: %s -v <edition> [-o block | -S slice [-L label]] [-P packing] [-a arch] [-B bsize] [-g geom] [-l badlist] [-T 44bsd|openbsd|netbsd|freebsd|freebsd22|freebsd45|nextstep] [-c] [-b boot] [-m m] [-n n] image [blocks]\n"
                        "  editions: %s\n", prog, filsys_editions_usage());
        return 1;
    }
    if (edition < 0) {
        fprintf(stderr, "%s: no filesystem version given; use -v <edition>\n", prog);
        return 1;
    }
    path = operand[0];
    struct badblocks_list bad = { NULL, 0, 0 };
    if (badfile && badblocks_list_parse(badfile, &bad))
        return 1;
    filsys_sandbox(path, 1, bootfile, 1);   /* the bad list is read */
    if (noperand > 1)
        blocks = (uint32_t)number("block count", operand[1], UINT32_MAX);

    if (flavor == 0 && (edition == FILSYS_UFS1 || edition == FILSYS_UFS2))
        flavor = host_flavor(edition);
    filsys_desc_t fmt = filsys_getformat(edition);
    /* Resolve the geometry spec and the -B block size the way the library will,
     * so the byte offset and default block count are computed in the final
     * block size. */
    filsys_geom_t geom = {0, -1, NULL};
    if (geom_spec) {
        const char *gerr = NULL;
        if (parse_geom(geom_spec, &geom, &gerr)) {
            fprintf(stderr, "%s: %s\n", prog, gerr ? gerr : "bad geometry");
            return 1;
        }
    }
    if (user_bsize && edition != FILSYS_UFS1 && edition != FILSYS_UFS2) {
        if (!fmt.dyn_bsize) {
            fprintf(stderr, "%s: -B block size is System-V-only\n", prog);
            return 1;
        }
        if (user_bsize != 512 && user_bsize != 1024 && user_bsize != 2048) {
            fprintf(stderr, "%s: bad block size %u (want 512, 1024 or 2048)\n", prog,
                    user_bsize);
            return 1;
        }
    }
    /* UFS counts its size in sectors, whatever its block size */
    uint32_t bsize = user_bsize && edition != FILSYS_UFS1 && edition != FILSYS_UFS2 ? user_bsize : fmt.bsize;
    uint64_t base = offblock * 512;    /* -o counts 512-byte blocks */

    /* A slice of a labelled disk (-S): the label says where it is and how
     * long; the image is not grown, and the size defaults to the slice. */
    if (label && slice == FILSYS_SLICE_NONE) {
        fprintf(stderr, "%s: -L names the label of the slice -S gives\n", prog);
        return 1;
    }
    if (slice != FILSYS_SLICE_NONE) {
        if (off_set) {
            fprintf(stderr, "%s: -S cannot be combined with -o\n", prog);
            return 1;
        }
        fd = open(path, O_RDWR);
        if (fd < 0)
            die("%s: %s\n", path, strerror(errno));
        memset(ed, 0, sizeof *ed);
        ed->fd = fd;
        ed->io = &filsys_io_file;
        ed->label = label;
        const char *why = NULL;
        if (filsys_label_bind(ed, slice, &why))
            die("%s: slice %d: %s\n", path, slice, why ? why : "cannot open");
        if (blocks == 0 && edition != FILSYS_PDP7)
            blocks = (uint32_t)(ed->imgsize / bsize);
        /* On a UNIX PC disk the 3B1's mkfs -a takes the free list's spacing
         * from the label (its mkfsdflt): a gap of 1, 2 on a floppy, and the
         * cylinder's data sectors, (sectors per track, even) times heads. */
        const char *lwhy = NULL;
        if (filsys_label_read(fd, label, lab, &lwhy) == 0 && !strcmp(lab->kind, "unixpc")) {
            if (m == 0)
                m = lab->floppy ? 2 : 1;
            if (n == 0)
                n = (uint16_t)((lab->sects & ~1u) * lab->heads);
        }
        memset(sopts, 0, sizeof *sopts);
        sopts->blocks = blocks;
        sopts->bsize = user_bsize;
        sopts->packing = packing;
        sopts->arch = arch;
        sopts->flavor = flavor;
        sopts->geom = (geom_spec ? &geom : NULL);
        sopts->m = m;
        sopts->n = n;
        sopts->via = ed;
        sopts->bad = bad.block;
        sopts->nbad = (uint32_t)bad.n;
        sopts->scan = scan;
        if (bootfile) {
            read_boot(bootfile, sboot);
            sopts->boot = sboot;
        }
        uint64_t swritten = 0;
        const char *err = NULL;
        int rc = filsys_mkfs(edition, &filsys_io_file, fd, 0, sopts, &swritten, &err);
        filsys_io_release(ed);
        close(fd);
        if (rc) {
            fprintf(stderr, "%s: %s: %s", prog, path, err ? err : "failed");
            return 1;
        }
        printf("%s: filesystem written in slice %d\n", path, slice);
        return 0;
    }

    /* The word-addressed PDP-7 has a fixed RB09 geometry; blocks/bsize do not
     * apply.  Resolve the codec for the size computation. */
    if (edition == FILSYS_PDP7) {
        const word_codec_t *word = fmt.word;
        if (packing && !(word = filsys_word_codec_by_name(packing))) {
            fprintf(stderr, "%s: unknown packing '%s'\n", prog, packing);
            return 1;
        }
        fd = open_image(path);
        if (fd < 0)
            die("%s: cannot open/create: %s\n", path, strerror(errno));
        uint64_t size = (uint64_t)P7_NBLOCKS * word->block_bytes;
        if (image_is_regular() && ftruncate(fd, (off_t)(base + size)) < 0)
            die("%s: ftruncate: %s\n", path, strerror(errno));
    } else {
        blocks = resolve_blocks(path, base, bsize, blocks);
        if (image_is_regular() &&
            ftruncate(fd, (off_t)(base + (uint64_t)blocks * bsize)) < 0)
            die("%s: ftruncate: %s\n", path, strerror(errno));
    }

    if (bootfile)
        read_boot(bootfile, boot);

    memset(opts, 0, sizeof *opts);
    opts->blocks = blocks;
    opts->bsize = user_bsize;
    opts->packing = packing;
    opts->arch = arch;
    opts->flavor = flavor;
    opts->geom = (geom_spec ? &geom : NULL);
    opts->m = m;
    opts->n = n;
    opts->boot = (bootfile ? boot : NULL);
    opts->bad = bad.block;
    opts->nbad = (uint32_t)bad.n;
    opts->scan = scan;

    uint64_t written = 0;
    const char *err = NULL;
    if (filsys_mkfs(edition, &filsys_io_file, fd, base, opts, &written, &err)) {
        fprintf(stderr, "%s: %s: %s", prog, path, err ? err : "failed");
        close(fd);
        return 1;
    }

    /* V1 rounds the volume up to a whole word; PDP-7's geometry is fixed, so the
     * actual size can differ from the pre-grown size.  Snap the image to it. */
    if (image_is_regular() && written && written != base + (uint64_t)blocks * bsize)
        if (ftruncate(fd, (off_t)(base + written)) < 0)
            die("%s: ftruncate: %s\n", path, strerror(errno));

    close(fd);
    badblocks_list_free(&bad);
    printf("%s: filesystem written\n", path);
    return 0;
}

int main(int argc, char **argv) {
    struct { uint8_t sboot[V7_MAXBSIZE]; uint8_t boot[V7_MAXBSIZE]; filsys_edition_t ed; filsys_label_t lab; filsys_mkfs_opts_t sopts; filsys_mkfs_opts_t opts; } *b = filsys_alloc(FILSYS_AL_SCRATCH, sizeof *b, 1);
    if (!b) {
        perror(argv[0]);
        return 1;
    }
    int rc = run(argc, argv, b->sboot, b->boot, &b->ed, &b->lab, &b->sopts, &b->opts);
    filsys_free(FILSYS_AL_SCRATCH, b, sizeof *b);
    return rc;
}
