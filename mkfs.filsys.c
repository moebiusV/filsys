/* Copyright (C) 2026 David Walther */
/* SPDX-License-Identifier: ISC */
/* mkfs.filsys.c - create a Research Unix (PDP-7 through 32V) filesystem in a
 * disk image.
 *
 * Usage:
 *     mkfs.filsys [-v <pdp7|v1|v6|v7|vax32|coherent|xenix|bsd29|bsd211|retrobsd>] [-o block] [-b boot]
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

static void die(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    exit(1);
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

static int run(int argc, char **argv, uint8_t *boot, filsys_mkfs_opts_t *opts) {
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
            flavor = filsys_flavor_by_name(l.arg);
            if (!flavor) {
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

    filsys_desc_t fmt = filsys_getformat(edition);
    filsys_geom_t geom = {0, -1, NULL};
    if (geom_spec) {
        const char *gerr = NULL;
        if (parse_geom(geom_spec, &geom, &gerr)) {
            fprintf(stderr, "%s: %s\n", prog, gerr ? gerr : "bad geometry");
            return 1;
        }
    }
    if (user_bsize && !fmt.is_ufs) {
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
    uint64_t base = offblock * 512;    /* -o counts 512-byte blocks */

    if (label && slice == FILSYS_SLICE_NONE) {
        fprintf(stderr, "%s: -L names the label of the slice -S gives\n", prog);
        return 1;
    }
    if (slice != FILSYS_SLICE_NONE && off_set) {
        fprintf(stderr, "%s: -S cannot be combined with -o\n", prog);
        return 1;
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

    const char *err = NULL;
    int rc = filsys_mkfs_image(edition, path, base, slice, label, opts, &err);
    badblocks_list_free(&bad);
    if (rc == FILSYS_MKFS_IMAGE)
        fprintf(stderr, "%s\n", err);
    else if (rc == FILSYS_MKFS_ASKED)
        fprintf(stderr, "%s: %s\n", prog, err);
    else if (rc)
        fprintf(stderr, "%s: %s: %s", prog, path, err ? err : "failed");
    if (rc)
        return 1;
    if (slice != FILSYS_SLICE_NONE)
        printf("%s: filesystem written in slice %d\n", path, slice);
    else
        printf("%s: filesystem written\n", path);
    return 0;
}

int main(int argc, char **argv) {
    struct { uint8_t boot[V7_MAXBSIZE]; filsys_mkfs_opts_t opts; } *b = filsys_alloc(FILSYS_AL_SCRATCH, sizeof *b, 1);
    if (!b) {
        perror(argv[0]);
        return 1;
    }
    int rc = run(argc, argv, b->boot, &b->opts);
    filsys_free(FILSYS_AL_SCRATCH, b, sizeof *b);
    return rc;
}
