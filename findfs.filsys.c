/* Copyright (C) 2026 David Walther */
/* SPDX-License-Identifier: ISC */
/* findfs.filsys.c - locate filesystem superblocks on a raw disk image.
 *
 * A V7 (and V4/V5/V6/32V/Coherent) disk is a set of *partitions* in one file, and the
 * partition table is compiled into the kernel, not stored on the disk.  This
 * tool finds the filesystems by looking for their superblocks directly, and -
 * with -i - by scanning for inode-table runs and tracing backwards to the
 * superblock (block 2 of a filesystem is its first inode-table block, so the
 * block just before an inode-table run is the superblock).  The latter finds
 * filesystems even when a damaged superblock defeats the direct scan.
 *
 * Detection is the library's job now: each edition's ops table carries a
 * `probe` method (v7fs.c/v1fs.c/pdp7fs.c), and this tool loops the shared
 * edition table (filsys_format_nth) calling it at each candidate offset.  The
 * scan policy (stride, skip-ahead, backtrace) and the reporting live here.
 *
 * Usage:
 *     findfs.filsys [-s N] [-i] <image>
 *
 * -s N   scan every N-th block (use the disk's blocks-per-cylinder, e.g. 418
 *        for an RP06, to speed up a big image)
 * -i     also trace inode-table runs backwards to their superblocks
 *
 * Each hit is printed as a diagnostic line followed by a ready-to-paste
 * mount command:
 *     fs @ block START  (byte BYTES)  V7  isize=N fsize=M  chain ok (...)
 *       mount.filsys -v v7 -o offset=BYTES <image> /mnt
 * Mount the partition in place by cutting and pasting that second line.
 */
#include <config.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>

#include <skalibs/genalloc.h>
#include <skalibs/sgetopt.h>

#include "byteorder.h"
#include "ffs.h"
#include "filsys_sandbox.h"
#include "filsys.h"
#include "filsys_ops.h"
#include "v7fs.h"
#include "pdp7fs.h"
#include <skalibs/stralloc.h>

enum { BSIZE = 512 };

/* The scan reads every block, most of them several times over.  A raw device
 * has no cache of its own, and one small read for each takes minutes where the
 * block device takes a second: so read in aligned chunks and keep a few, for
 * the probes go from a candidate's start to what lies further in and back. */
enum { CHUNK = 65536, NCHUNK = 32 };
static struct chunk {
    uint64_t at, used;
    size_t len;              /* bytes read; 0 for an empty slot */
    uint8_t b[CHUNK];
} chunks[NCHUNK];
static uint64_t ticks;

static const struct chunk *chunk_at(int fd, uint64_t at) {
    struct chunk *c = &chunks[0];
    for (int i = 0; i < NCHUNK; i++) {
        if (chunks[i].len && chunks[i].at == at) {
            chunks[i].used = ++ticks;
            return &chunks[i];
        }
        if (chunks[i].used < c->used)
            c = &chunks[i];
    }
    ssize_t r = filsys_pread(fd, c->b, CHUNK, at);
    c->len = r > 0 ? (size_t)r : 0;
    c->at = at;
    c->used = ++ticks;
    return r < 0 ? NULL : c;
}

/* As filsys_pread: the bytes there are, short at the end of the image.  A chunk
 * that cannot be read (a bad sector) leaves the caller's own range to be read
 * by itself. */
static ssize_t cached_pread(int fd, void *buf, size_t n, uint64_t off) {
    size_t done = 0;
    while (done < n) {
        uint64_t pos = off + done, at = pos - pos % CHUNK;
        const struct chunk *c = chunk_at(fd, at);
        if (!c)
            return filsys_pread(fd, buf, n, off);
        if (pos - at >= c->len)
            break;
        size_t k = c->len - (size_t)(pos - at);
        if (k > n - done)
            k = n - done;
        memcpy((uint8_t *)buf + done, c->b + (pos - at), k);
        done += k;
    }
    return (ssize_t)done;
}

/* filsys_io_file's read through the cache; findfs writes nothing. */
static int cached_read(filsys_edition_t *fs, void *buf, size_t n, off_t off) {
    ssize_t r = cached_pread(fs->fd, buf, n, (uint64_t)off);
    if (r < 0)
        return -EIO;
    memset((uint8_t *)buf + r, 0, n - (size_t)r);
    return 0;
}
static int no_write(filsys_edition_t *fs, const void *buf, size_t n, off_t off) {
    (void)fs, (void)buf, (void)n, (void)off;
    return -EROFS;
}
static const filsys_io_t scan_io = { cached_read, no_write, NULL, NULL };

/* ---- class -> canonical -v token ------------------------------------------ */

const char *canonical_token(const char *class) {
    if (!strncmp(class, "v1,", 3))         return "v1";
    if (!strncmp(class, "v4,", 3))         return "v6";
    if (!strncmp(class, "v7,", 3))         return "v7";
    if (!strncmp(class, "v8 or v10", 9))   return "v8";
    if (!strncmp(class, "v10,", 4))        return "v10";
    if (!strncmp(class, "sysvr2", 6))      return "sysvr2";
    if (!strncmp(class, "32V", 3))         return "vax32";
    if (!strcmp(class, "Coherent"))        return "coherent";
    if (!strcmp(class, "Xenix"))           return "xenix";
    if (!strcmp(class, "3BSD to 4.1BSD"))  return "bsd41";
    if (!strcmp(class, "UFS1"))            return "ufs1";
    if (!strcmp(class, "UFS2"))            return "ufs2";
    if (!strcmp(class, "2.9BSD"))          return "bsd29";
    if (!strcmp(class, "2.11BSD"))         return "bsd211";
    if (!strcmp(class, "sysvr4"))          return "sysvr4";
    if (!strcmp(class, "v9"))              return "v9";
    return class;
}

static int edition_selector(const char *class) {
    return filsys_edition_by_name(canonical_token(class));
}

static int matches(int filter, const char *class) {
    return filter < 0 || filter == FILSYS_UNIX || edition_selector(class) == filter;
}

/* ---- inode-table backtrace helpers ---------------------------------------- */

static int inode_ok(const uint8_t *d) {
    uint16_t mode = bo_get16le(d);
    if (mode == 0)
        return 1;
    uint16_t t = mode & 0170000;
    if (t != 0100000 && t != 0040000 && t != 0020000 && t != 0060000)
        return 0;
    return bo_get16le(d + 2) < 128 && bo_get16le(d + 4) < 256 && bo_get16le(d + 6) < 256;
}

static int inode_block(const uint8_t *b) {
    int ok = 0, used = 0;
    for (int i = 0; i < 8; i++) {
        const uint8_t *d = b + i * 64;
        if (inode_ok(d)) ok++;
        if (bo_get16le(d) != 0) used++;
    }
    return ok >= 6 && used > 0;
}

/* ---- candidate collection + reporting -------------------------------------- */

static int show_tells;        /* -V: print the tells that named a UFS volume's system */

struct cand {
    uint64_t blk;
    uint64_t byte;
    char     class_desc[48];
    char     ed[16];
    char     note[48];
    char     marks[352];
    uint16_t isz;
    filsys_bno_t fsz;
    uint32_t segs;
    int      root;
    int      bitmap;
    int      readonly;
    int      valid;
    uint64_t end;
    const char *why;
    int      drop;
    size_t   seq;          /* the order found in, which settles ties */
};

static genalloc cands_ga = GENALLOC_ZERO;   /* struct cand */

static void add_cand(uint64_t blk, uint64_t byte, const char *class, const char *note,
                     const char *marks, uint16_t isz, filsys_bno_t fsz, uint32_t segs, int root,
                     int bitmap, int valid, uint64_t end, const char *why) {
    struct cand c = { .blk = blk, .byte = byte, .isz = isz, .fsz = fsz,
                      .segs = segs, .root = root, .bitmap = bitmap,
                      .valid = valid, .end = end, .why = why,
                      .seq = genalloc_len(struct cand, &cands_ga) };
    snprintf(c.class_desc, sizeof c.class_desc, "%s", class);
    snprintf(c.ed, sizeof c.ed, "%s", canonical_token(class));
    snprintf(c.note, sizeof c.note, "%s", note ? note : "");
    snprintf(c.marks, sizeof c.marks, "%s", marks ? marks : "");
    if (!genalloc_append(struct cand, &cands_ga, &c)) {
        fprintf(stderr, "findfs.filsys: out of memory\n");
        exit(1);
    }
}

/* What the walk of the volume at a place says of it. */
typedef struct {
    filsys_detect_t det;
    int judged;                 /* det is filled */
    char note[64];              /* UFS: in place of the probe's, or "" */
    char tells[352];            /* UFS with -V: who probably made it */
} verdict_t;

/* Judge what lies at `byte`, or in `slice`.  A UFS volume is opened, which
 * reads all of it where its superblock leaves more than one system; -V reads
 * all of it whatever that says.  Solaris's form keeps what the probe saw. */
static void judge(verdict_t *v, const char *image, uint64_t byte, int slice,
                  const char *label) {
    const char *why = NULL;
    filsys_detect_t *det = &v->det;
    int fd = open(image, O_RDONLY);
    uint64_t size = 0;
    v->judged = fd >= 0 && filsys_dev_size(fd, &size) == 0 &&
                filsys_detect_slice(det, fd, byte, size, slice, label, FILSYS_UNIX,
                                    &why) == 0 &&
                filsys_survey(det, image, byte, slice, label) == 0;
    if (fd >= 0)
        close(fd);
    if (!v->judged || (det->edition != FILSYS_UFS1 && det->edition != FILSYS_UFS2))
        return;
    if (show_tells)
        snprintf(v->tells, sizeof v->tells, "%s", det->marks);
    if (det->note && !strncmp(det->note, "Solaris", 7))
        return;
    filsys_t *k = NULL;
    if (filsys_open_found(&k, det, image, byte, slice, label, getuid(), getgid()))
        return;
    if (show_tells && filsys_marks(k, v->tells, sizeof v->tells))
        snprintf(v->tells, sizeof v->tells, "%s", det->marks);
    const char *note = filsys_note(k);
    if (note)
        snprintf(v->note, sizeof v->note, "%s", note);
    (void)filsys_close(k);
}

/* The lines under a filesystem's: who made it, and what could not be told
 * apart.  Returns the edition it is, or NULL if nothing was learnt. */
static const char *survey_say(const verdict_t *v, const char **arch) {
    char names[96];
    if (!v->judged)
        return NULL;
    const filsys_detect_t *det = &v->det;
    *arch = det->arch;
    if (v->tells[0])
        printf("  probably made by: %s\n", v->tells);
    if (filsys_detect_editions(det, names, sizeof names) > 1)
        printf("  could be any of: %s (-v picks%s)\n", names,
               !strcmp(names, "v7|sysiii") ? ", sysiii with -o arch=pdp11" : "");
    if (ffs_systems_text(det->systems, names, sizeof names) > 1)
        printf("  could be from: %s (-o system= picks)\n", names);
    return filsys_getformat(det->edition).name;
}

static void print_cand(const char *image, const struct cand *c) {
    verdict_t *v = filsys_alloc(FILSYS_AL_SCRATCH, sizeof *v, 1);
    if (v)
        judge(v, image, c->byte, FILSYS_SLICE_NONE, NULL);
    const char *note = v && v->note[0] ? v->note : c->note;
    printf("found a %s filesystem", c->class_desc);
    if (note[0])
        printf(" (%s)", note);
    printf(" at block %llu (byte %llu), isize=%u fsize=%llu", (unsigned long long)c->blk,
           (unsigned long long)c->byte, c->isz, c->fsz);
    if (c->bitmap)
        printf(", bitmap free list");
    else
        printf(", chain ok (%u segs)", c->segs);
    if (c->root)
        printf(", root inode ok");
    printf("\n");
    const char *arch = NULL;
    const char *is = v ? survey_say(v, &arch) : NULL;
    printf("  mount.filsys -v %s -o %s%s%s%soffset=%llu %s /mnt\n",
           is ? is : c->ed, c->readonly ? "ro," : "", arch ? "arch=" : "",
           arch ? arch : "", arch ? "," : "", (unsigned long long)c->byte, image);
    if (v)
        filsys_free(FILSYS_AL_SCRATCH, v, sizeof *v);
}

static void print_miss(const struct cand *c) {
    printf("fs @ block %llu  (byte %llu)  %s%s%s%s  isize=%u fsize=%llu  REJECTED: %s\n",
           (unsigned long long)c->blk, (unsigned long long)c->byte, c->class_desc,
           c->note[0] ? " (" : "", c->note[0] ? c->note : "",
           c->note[0] ? ")" : "", c->isz, c->fsz, c->why);
}

static int cand_cmp(const void *a, const void *b) {
    const struct cand *ca = a, *cb = b;
    if (ca->valid != cb->valid)
        return ca->valid ? -1 : 1;
    if (ca->byte != cb->byte)
        return ca->byte < cb->byte ? -1 : 1;
    /* qsort() need not keep the order of equals, and the C libraries differ */
    return ca->seq < cb->seq ? -1 : ca->seq > cb->seq;
}

static void emit(const char *image, int verbose) {
    struct cand *cands = genalloc_s(struct cand, &cands_ga);
    size_t ncand = genalloc_len(struct cand, &cands_ga);
    for (size_t i = 0; i < ncand; i++) {
        if (!cands[i].valid || cands[i].drop)
            continue;
        for (size_t j = 0; j < ncand; j++) {
            if (j == i)
                continue;
            if (cands[j].byte >= cands[i].byte && cands[j].byte < cands[i].end)
                cands[j].drop = 1;
        }
    }
    if (ncand)
        qsort(cands, ncand, sizeof *cands, cand_cmp);
    for (size_t i = 0; i < ncand; i++) {
        if (cands[i].drop)
            continue;
        if (cands[i].valid)
            print_cand(image, &cands[i]);
        else if (verbose)
            print_miss(&cands[i]);
    }
}

/* Run one edition's probe at `base` (the filesystem start byte). */
static int probe_one_with(const filsys_format_t *f, int fd, uint64_t base, int bsize,
                     uint64_t sz, filsys_probe_t *res, filsys_edition_t *st) {
    memset(st, 0, sizeof *st);
    st->desc = filsys_getformat(f->edition);
    if (!st->desc.ops)
        return 0;
    st->fd = fd;
    st->io = &scan_io;
    return st->desc.ops->probe(st, &scan_io, base, bsize, sz, res);
}

static int probe_one(const filsys_format_t *f, int fd, uint64_t base, int bsize,
                     uint64_t sz, filsys_probe_t *res) {
    struct { filsys_edition_t st; } *b = filsys_alloc(FILSYS_AL_SCRATCH, sizeof *b, 1);
    if (!b)
        return -ENOMEM;
    int rc = probe_one_with(f, fd, base, bsize, sz, res, &b->st);
    filsys_free(FILSYS_AL_SCRATCH, b, sizeof *b);
    return rc;
}

/* A "strong" edition identifies itself by a superblock magic word or the V8
 * family's rearranged superblock, so it takes precedence over the heuristic
 * (no-magic) V7/32V/Coherent/BSD probes -- exactly the precedence findfs had
 * before the per-edition fold (System V checked before V7, V8 before BSD). */
static int edition_is_strong(const filsys_format_t *f) {
    filsys_desc_t d = filsys_getformat(f->edition);
    return d.sb_decode != NULL || d.magic != 0;
}

/* The block sizes to try for one edition: the descriptor's own for the byte-
 * addressed formats, and the full V8-family range (1024/4096 for V8/V10, 8192
 * for V9) for the rearranged-superblock editions. */
static int edition_bsizes(const filsys_format_t *f, int sizes[3]) {
    filsys_desc_t d = filsys_getformat(f->edition);
    if (!d.sb_decode) {
        sizes[0] = (int)d.bsize;
        return 1;
    }
    if (f->edition == FILSYS_V9) {
        sizes[0] = 8192;
        return 1;
    }
    sizes[0] = 1024; sizes[1] = 4096;
    return 2;   /* V8 / V10 */
}

/* A labelled disk: report what each slice the label names holds, and the line
 * that mounts it.  Returns -1 when the image has no label (scan it instead),
 * else the exit status. */
static int findfs_label_with(const char *image, const char *label, int only, int filter,
                        int verbose, filsys_edition_t *ed, filsys_label_t *lab, filsys_detect_t *det) {
    int fd = open(image, O_RDONLY);
    if (fd < 0) { perror(image); return 1; }
    memset(ed, 0, sizeof *ed);
    ed->fd = fd;
    ed->io = &filsys_io_file;
    ed->label = label;
    const char *kind = NULL, *why = NULL;
    int mask = filsys_label_slices(ed, &kind, &why);
    if (mask == -ENOENT && only == FILSYS_SLICE_NONE &&
        (!label || !strcmp(label, "none"))) {
        close(fd);
        return -1;
    }
    if (mask < 0) {
        fprintf(stderr, "findfs.filsys: %s: %s\n", image,
                mask == -ENOENT && !label ? "-S given, but the image has no disk label"
                                          : why ? why : "bad disk label");
        close(fd);
        return 1;
    }
    const char *lwhy = NULL;
    int floppy = filsys_label_read(fd, label, lab, &lwhy) == 0 && lab->floppy;
    printf("%s disk label%s\n", kind, floppy ? " (floppy)" : "");
    int found = 0;
    for (int s = 0; s < FILSYS_NSLICE; s++) {
        if (!(mask & (1 << s)) || (only != FILSYS_SLICE_NONE && s != only))
            continue;
        why = NULL;
        if (filsys_detect_slice(det, fd, 0, 0, s, label, filter, &why) != 0) {
            if (verbose)
                printf("slice %d  REJECTED: %s %s\n", s, why ? why : "no filesystem",
                       filsys_detect_near_misses());
            continue;
        }
        const char *name = filsys_getformat(det->edition).name;
        verdict_t *v = filsys_alloc(FILSYS_AL_SCRATCH, sizeof *v, 1);
        if (v)
            judge(v, image, 0, s, label);
        printf("found a %s filesystem in slice %d", name, s);
        if (det->byteorder)
            printf(" (%s)", det->byteorder);
        const char *note = v && v->note[0] ? v->note : det->note;
        if (note && note[0])
            printf(" [%s]", note);
        printf("\n");
        const char *arch = NULL;
        const char *is = v ? survey_say(v, &arch) : NULL;
        if (is)
            name = is;
        printf("  mount.filsys -v %s -o %s%s%sslice=%d%s%s %s /mnt\n", name,
               arch ? "arch=" : "", arch ? arch : "", arch ? "," : "", s,
               label ? ",label=" : "", label ? label : "", image);
        if (v)
            filsys_free(FILSYS_AL_SCRATCH, v, sizeof *v);
        found++;
    }
    close(fd);
    return found ? 0 : 1;
}

static int findfs_label(const char *image, const char *label, int only, int filter,
                        int verbose) {
    struct { filsys_edition_t ed; filsys_label_t lab; filsys_detect_t det; } *b = filsys_alloc(FILSYS_AL_SCRATCH, sizeof *b, 1);
    if (!b)
        return -ENOMEM;
    int rc = findfs_label_with(image, label, only, filter, verbose, &b->ed, &b->lab, &b->det);
    filsys_free(FILSYS_AL_SCRATCH, b, sizeof *b);
    return rc;
}

static int usage(void) {
    fprintf(stderr, "usage: findfs.filsys [-v <edition>] [-s N] [-i] [-V] [-S slice] [-L label] <image>\n"
                    "  editions: %s\n", filsys_editions_usage());
    return 2;
}

static int run(int argc, char **argv, filsys_edition_t *st) {
    int stride = 1, backtrace = 0, edition_filter = -1, verbose = 0;
    const char *image = NULL;
    int only = FILSYS_SLICE_NONE;
    const char *label = NULL;      /* -L: the kind of label, or NULL: found */
    subgetopt l = SUBGETOPT_ZERO;
    char const *const *args = (char const *const *)argv;
    for (;;) {
        int c = subgetopt_r(argc, args, ":v:s:iVS:L:", &l);
        if (c == -1) {
            /* after "--" there are only operands */
            int rest = l.ind > 1 && !strcmp(args[l.ind - 1], "--");
            if (l.ind >= argc)
                break;
            do {
                if (!image)
                    image = args[l.ind];
                l.ind++;
            } while (rest && l.ind < argc);
            if (l.ind >= argc)
                break;
            continue;
        }
        switch (c) {
        case 'v':
            edition_filter = filsys_parse_edition("findfs.filsys", l.arg);
            if (edition_filter < 0)
                return 2;
            break;
        case 's': {
            char *end = NULL;
            long v = strtol(l.arg, &end, 10);
            if (end == l.arg || *end || v < 1 || v > 1 << 30) {
                fprintf(stderr, "findfs.filsys: bad stride '%s'\n", l.arg);
                return 2;
            }
            stride = (int)v;
            break;
        }
        case 'i': backtrace = 1; break;
        case 'V': verbose = 1; show_tells = 1; break;
        case 'L': label = l.arg; break;
        case 'S': {
            char *end = NULL;
            long v = strtol(l.arg, &end, 10);
            if (end == l.arg || *end || v < 0 || v >= FILSYS_NSLICE) {
                fprintf(stderr, "findfs.filsys: bad slice '%s'\n", l.arg);
                return 2;
            }
            only = (int)v;
            break;
        }
        default:
            fprintf(stderr, "%s: %s -- '%c'\n", argv[0],
                    c == ':' ? "option requires an argument" : "invalid option", l.problem);
            return usage();
        }
    }
    if (!image || stride < 1)
        return usage();
    filsys_sandbox(image, 0, NULL, 1);

    int lrc = findfs_label(image, label, only,
                           edition_filter < 0 ? FILSYS_UNIX : edition_filter, verbose);
    if (lrc >= 0)
        return lrc;

    int fd = open(image, O_RDONLY);
    if (fd < 0) { perror(image); return 1; }
    uint64_t sz = 0;
    if (filsys_dev_size(fd, &sz) || sz < BSIZE) { fprintf(stderr, "cannot size image\n"); return 1; }
    uint64_t nblocks = sz / BSIZE;
    stralloc sa = STRALLOC_ZERO;
    if (!stralloc_ready(&sa, BSIZE)) { fprintf(stderr, "out of memory\n"); return 1; }
    uint8_t *sb_buf = (uint8_t *)sa.s;

    int found = 0;
    uint64_t skip_end = 0;

    /* One pass over filesystem-start offsets (512-byte units).  A bsize-byte-block
     * filesystem stores its superblock at block 1 = byte bsize, so its start is
     * bsize-aligned; each edition's probe is tried only where its block size
     * aligns. */
    for (uint64_t base512 = 0; base512 < nblocks; base512 += (uint64_t)stride) {
        uint64_t base = (uint64_t)base512 * BSIZE;
        if (base < skip_end) {
            /* Jump to the end of the filesystem just found, so that the next
             * one is probed where it starts: the loop's += stride comes after
             * this, and a filesystem beginning right at the end of the last
             * (System V R2's /usr after its root) was skipped by one block. */
            uint64_t next = (skip_end + BSIZE - 1) / BSIZE;
            if (next > base512 + (uint64_t)stride)
                base512 = next - (uint64_t)stride;
            continue;
        }

        int strong_hit = 0;
        for (int pass = 0; pass < 2; pass++) {
            if (pass == 1 && strong_hit)
                break;   /* a magic/V8 match outranks the heuristic probes */
            for (size_t i = 0; ; i++) {
                const filsys_format_t *f = filsys_format_nth(i);
                if (!f)
                    break;
                if (f->edition == FILSYS_PDP7)
                    continue;   /* word-addressed, probed below */
                if ((pass == 0) != edition_is_strong(f))
                    continue;
                int sizes[3];
                int ns = edition_bsizes(f, sizes);
                for (int b = 0; b < ns; b++) {
                    int bsize = sizes[b];
                    if (base % (uint64_t)bsize != 0 || base + (uint64_t)bsize > sz)
                        continue;
                    filsys_probe_t res;
                    memset(&res, 0, sizeof res);
                    int r = probe_one(f, fd, base, bsize, sz, &res);
                    if (r == 1 && matches(edition_filter, res.class)) {
                        uint64_t de = base + (uint64_t)res.fsize * res.blocksize;
                        add_cand(base512, base, res.class, res.note, res.marks, res.isize, res.fsize, res.segs,
                                 strcmp(res.class, "v4, v5, v6 or usgpg3") != 0,
                                 res.bitmap, 1, de, NULL);
                        genalloc_s(struct cand, &cands_ga)[genalloc_len(struct cand, &cands_ga) - 1]
                            .readonly = res.readonly;
                        if (de > skip_end)
                            skip_end = de;
                        /* V8 and its kin have no magic word: what fits one may
                         * fit another, so the rest are still looked for */
                        if (pass == 0 && !filsys_getformat(f->edition).sb_decode)
                            strong_hit = 1;
                        found++;
                    } else if (r == 2 && matches(edition_filter, res.class)) {
                        add_cand(base512, base, res.class, res.note, res.marks, res.isize, res.fsize, 0,
                                 0, res.bitmap, 0, 0, res.why);
                        found++;
                    }
                }
            }
        }

        /* inode-table backtrace: is block base+2 the first i-list block of a
         * filesystem whose (damaged) superblock sits at base+1? */
        if (backtrace && base + 2 * (uint64_t)BSIZE <= sz &&
            cached_pread(fd, sb_buf, BSIZE, base + 2 * BSIZE) == BSIZE &&
            inode_block(sb_buf)) {
            filsys_probe_t res;
            memset(&res, 0, sizeof res);
            int r = 0;
            for (size_t i = 0; ; i++) {
                const filsys_format_t *f = filsys_format_nth(i);
                if (!f)
                    break;
                if (f->edition != FILSYS_V7 && f->edition != FILSYS_V6)
                    continue;
                r = probe_one(f, fd, base, 512, sz, &res);
                if (r >= 1)
                    break;
                r = 0;
            }
            if (r >= 1 && matches(edition_filter, res.class)) {
                printf("fs @ block %llu  (byte %llu)  %s  isize=%u fsize=%llu   [via inode backtrace]\n",
                       (unsigned long long)base512, (unsigned long long)base, res.class, res.isize, res.fsize);
                found++;
            }
        }
    }
    stralloc_free(&sa);

    emit(image, verbose);

    /* PDP-7 (V0): word-addressed, at a fixed surface offset, so it never lands in
     * the byte-aligned block scan above.  p7_probe tries all three codecs at both
     * surfaces itself. */
    {
        memset(st, 0, sizeof *st);
        st->desc = filsys_getformat(FILSYS_PDP7);
        st->fd = fd;
        st->io = &scan_io;
        filsys_probe_t res;
        memset(&res, 0, sizeof res);
        if (st->desc.ops->probe(st, &scan_io, 0, 0, sz, &res) == 1 &&
            matches(edition_filter, res.class)) {
            printf("fs @ byte %llu  PDP-7 (%s)  chain ok (%u segs), root inode ok\n",
                   (unsigned long long)res.base, res.packing ? res.packing : "rb09", res.segs);
            printf("  mount.filsys -v pdp7 -o offset=%llu -o packing=%s %s /mnt\n",
                   (unsigned long long)res.base, res.packing ? res.packing : "rb09", image);
            found++;
        }
    }

    close(fd);
    return found ? 0 : 1;
}

int main(int argc, char **argv) {
    struct { filsys_edition_t st; } *b = filsys_alloc(FILSYS_AL_SCRATCH, sizeof *b, 1);
    if (!b) {
        perror(argv[0]);
        return 1;
    }
    int rc = run(argc, argv, &b->st);
    filsys_free(FILSYS_AL_SCRATCH, b, sizeof *b);
    return rc;
}
