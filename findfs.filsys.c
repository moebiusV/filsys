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

/* ---- candidate reporting ------------------------------------------------- */

static int show_tells;        /* -V: print the tells that named a UFS volume's system */

struct cand {
    uint64_t blk;
    uint64_t byte;
    char     class_desc[48];
    int      orig_ed;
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
    filsys_detect_t det;   /* strongest probe hit at this offset */
};

static genalloc cands_ga = GENALLOC_ZERO;   /* struct cand */

static void add_cand(uint64_t blk, uint64_t byte, const filsys_detect_t *det,
                     int valid, uint64_t end, const char *why) {
    struct cand c;
    memset(&c, 0, sizeof c);
    c.blk = blk;
    c.byte = byte;
    if (det) {
        c.det = *det;
        c.orig_ed = det->edition;
        c.isz = det->isize;
        c.fsz = det->fsize;
        c.segs = det->segs;
        c.root = det->edition != FILSYS_V6;
        c.bitmap = det->bitmap;
        c.readonly = det->readonly;
        snprintf(c.class_desc, sizeof c.class_desc, "%s",
                 det->class_name ? det->class_name : "unknown");
        snprintf(c.note, sizeof c.note, "%s", det->note ? det->note : "");
        snprintf(c.marks, sizeof c.marks, "%s", det->marks);
    }
    c.valid = valid;
    c.end = end;
    c.why = why;
    c.seq = genalloc_len(struct cand, &cands_ga);
    if (!genalloc_append(struct cand, &cands_ga, &c)) {
        fprintf(stderr, "findfs.filsys: out of memory\n");
        exit(1);
    }
}

static int filter_matches(int filter, const filsys_detect_t *det) {
    if (filter < 0 || filter == FILSYS_UNIX)
        return 1;
    if (det->edition == filter)
        return 1;
    for (int i = 0; i < det->neditions; i++)
        if (det->editions[i] == filter)
            return 1;
    return 0;
}

/* What the walk of the volume at a place says of it. */
typedef struct {
    filsys_detect_t det;
    int judged;                 /* det is filled */
    char note[64];              /* UFS: in place of the probe's, or "" */
    char tells[352];            /* UFS with -V: who probably made it */
} verdict_t;

/* Judge what lies at `byte`, or in `slice`, through the single library path.
 * Solaris's form keeps what the probe saw. */
static void judge(verdict_t *v, const char *image, uint64_t byte, int slice,
                  const char *label) {
    const char *why = NULL;
    filsys_detect_t *det = &v->det;
    memset(v, 0, sizeof *v);
    v->judged = filsys_identify_disk(det, image, byte, slice, label,
                                     FILSYS_UNIX, NULL, &why) == 0;
    if (!v->judged || !filsys_getformat(det->edition).is_ufs)
        return;
    if (show_tells)
        snprintf(v->tells, sizeof v->tells, "%s", det->marks);
    if (det->note && !strncmp(det->note, "Solaris", 7))
        return;
    filsys_t *k = NULL;
    const char *errmsg = NULL;
    filsys_geom_t geom = { det->blocksize, det->freemap, (char *)det->byteorder };
    if (filsys_open_disk_system(&k, det->edition, image, 1, byte, getuid(),
                                getgid(), det->packing, det->arch, 0, &geom, 1,
                                &errmsg, slice, label,
                                filsys_detect_system_name(det)))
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

static int print_cand(const char *image, const struct cand *c, int filter) {
    verdict_t *v = filsys_alloc(FILSYS_AL_SCRATCH, sizeof *v, 1);
    if (v)
        judge(v, image, c->byte, FILSYS_SLICE_NONE, NULL);
    const filsys_detect_t *det = (v && v->judged) ? &v->det : &c->det;
    if (!filter_matches(filter, det)) {
        if (v)
            filsys_free(FILSYS_AL_SCRATCH, v, sizeof *v);
        return 0;
    }
    const char *label_name = c->class_desc;
    if (v && v->judged && v->det.neditions == 1 && v->det.edition != c->orig_ed)
        label_name = filsys_getformat(v->det.edition).name;
    else if (v && v->judged && v->det.neditions == 1 && v->det.edition == FILSYS_SYSIII)
        label_name = filsys_getformat(FILSYS_SYSIII).name;
    const char *note = v && v->note[0] ? v->note : c->note;
    printf("found a %s filesystem", label_name);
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
           is ? is : filsys_getformat(det->edition).name,
           c->readonly ? "ro," : "", arch ? "arch=" : "",
           arch ? arch : "", arch ? "," : "", (unsigned long long)c->byte, image);
    if (v)
        filsys_free(FILSYS_AL_SCRATCH, v, sizeof *v);
    return 1;
}

static void print_miss(const struct cand *c) {
    printf("fs @ block %llu  (byte %llu)  REJECTED: %s\n",
           (unsigned long long)c->blk, (unsigned long long)c->byte,
           c->why ? c->why : "near miss");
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

static int emit(const char *image, int verbose, int filter) {
    struct cand *cands = genalloc_s(struct cand, &cands_ga);
    size_t ncand = genalloc_len(struct cand, &cands_ga);
    int printed = 0;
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
            printed += print_cand(image, &cands[i], filter);
        else if (verbose)
            print_miss(&cands[i]);
    }
    return printed;
}

/* Report slice `s` as `label` names it (NULL: the disk's own), printing
 * `head`'s "disk label" line first where one is given.  1 if it holds a
 * filesystem. */
static int print_slice(const char *image, int s, const char *label, int filter,
                       int verbose, const char *head) {
    const char *why = NULL;
    verdict_t *v = filsys_alloc(FILSYS_AL_SCRATCH, sizeof *v, 1);
    if (!v)
        return 0;
    v->judged = filsys_identify_disk(&v->det, image, 0, s, label, filter,
                                     NULL, &why) == 0;
    if (!v->judged) {
        if (verbose)
            printf("slice %d  REJECTED: %s %s\n", s, why ? why : "no filesystem",
                   filsys_detect_near_misses());
        filsys_free(FILSYS_AL_SCRATCH, v, sizeof *v);
        return 0;
    }
    filsys_detect_t *det = &v->det;
    if (filsys_getformat(det->edition).is_ufs)
        judge(v, image, 0, s, label);
    const char *name = filsys_getformat(det->edition).name;
    if (head)
        printf("%s disk label\n", head);
    printf("found a %s filesystem in slice %d", name, s);
    if (det->byteorder)
        printf(" (%s)", det->byteorder);
    const char *note = v->note[0] ? v->note : det->note;
    if (note && note[0])
        printf(" [%s]", note);
    printf("\n");
    const char *arch = NULL;
    const char *is = survey_say(v, &arch);
    if (is)
        name = is;
    printf("  mount.filsys -v %s -o %s%s%sslice=%d%s%s %s /mnt\n", name,
           arch ? "arch=" : "", arch ? arch : "", arch ? "," : "", s,
           label ? ",label=" : "", label ? label : "", image);
    filsys_free(FILSYS_AL_SCRATCH, v, sizeof *v);
    return 1;
}

/* A labelled disk: report what each slice the label names holds, and the line
 * that mounts it.  Returns -1 when the image has no label (scan it instead),
 * else the exit status. */
static int findfs_label(const char *image, const char *label, int only, int filter,
                        int verbose) {
    filsys_edition_t ed_store = {0};
    filsys_edition_t *ed = &ed_store;
    filsys_label_t lab_store = {0};
    filsys_label_t *lab = &lab_store;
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
        found += print_slice(image, s, label, filter, verbose, NULL);
    }
    /* A hybrid disk: what only another of its labels reaches */
    if (!label && only == FILSYS_SLICE_NONE) {
        enum { MAXL = 8 };
        filsys_label_t *l = filsys_alloc(FILSYS_AL_SCRATCH, MAXL * sizeof *l, 1);
        int nl = l ? filsys_label_others(fd, l, MAXL) : 0;
        for (int i = 0; i < nl; i++) {
            const char *head = l[i].kind;
            for (int s = 0; s < FILSYS_NSLICE; s++)
                if ((l[i].mask & (1 << s)) &&
                    print_slice(image, s, l[i].kind, filter, 0, head)) {
                    head = NULL;
                    found++;
                }
        }
        if (l)
            filsys_free(FILSYS_AL_SCRATCH, l, MAXL * sizeof *l);
    }
    close(fd);
    return found ? 0 : 1;
}

static int usage(void) {
    fprintf(stderr, "usage: findfs.filsys [-v <edition>] [-s N] [-i] [-V] [-S slice] [-L label] <image>\n"
                    "  editions: %s\n", filsys_editions_usage());
    return 2;
}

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

static int run(int argc, char **argv) {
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
    filsys_detect_t *hits = filsys_alloc(FILSYS_AL_SCRATCH,
                                         FILSYS_CANDIDATES * sizeof *hits, 1);
    if (!hits) { fprintf(stderr, "out of memory\n"); stralloc_free(&sa); close(fd); return 1; }

    /* One pass over filesystem-start offsets (512-byte units), calling the
     * single library probe orchestrator at each offset. */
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

        int n = filsys_detect_all_via(hits, FILSYS_CANDIDATES, &scan_io, fd,
                                      NULL, sz, base, sz);
        if (n > 0) {
            int pick = 0;
            for (int i = 1; i < n; i++)
                if (hits[i].conf > hits[pick].conf)
                    pick = i;
            uint64_t de = base + (uint64_t)hits[pick].fsize * hits[pick].blocksize;
            add_cand(base512, base, &hits[pick], 1, de, NULL);
            if (de > skip_end)
                skip_end = de;
        } else if (verbose && filsys_detect_near_misses()[0]) {
            add_cand(base512, base, NULL, 0, 0,
                     strdup(filsys_detect_near_misses()));
        }

        /* inode-table backtrace: is block base+2 the first i-list block of a
         * filesystem whose (damaged) superblock sits at base+1? */
        if (backtrace && n == 0 && base + 2 * (uint64_t)BSIZE <= sz &&
            cached_pread(fd, sb_buf, BSIZE, base + 2 * BSIZE) == BSIZE &&
            inode_block(sb_buf) && filsys_detect_near_misses()[0]) {
            printf("fs @ block %llu  (byte %llu)  %s   [via inode backtrace]\n",
                   (unsigned long long)base512, (unsigned long long)base,
                   filsys_detect_near_misses());
            found++;
        }
    }
    filsys_free(FILSYS_AL_SCRATCH, hits, FILSYS_CANDIDATES * sizeof *hits);
    stralloc_free(&sa);

    found += emit(image, verbose, edition_filter);

    /* PDP-7 (V0): word-addressed, at a fixed surface offset (0 or surface 1),
     * so it may not land on a 512-byte boundary in the scan above. */
    {
        filsys_detect_t p7;
        uint64_t at = 0;
        if (filsys_detect_pdp7_surface(&p7, &at, &scan_io, fd, NULL, 0, sz) &&
            filter_matches(edition_filter, &p7)) {
            int dup = 0;
            struct cand *cands = genalloc_s(struct cand, &cands_ga);
            size_t ncand = genalloc_len(struct cand, &cands_ga);
            for (size_t i = 0; i < ncand; i++)
                if (cands[i].valid && !cands[i].drop && cands[i].byte == at &&
                    filsys_getformat(cands[i].det.edition).word)
                    dup = 1;
            if (!dup) {
                printf("fs @ byte %llu  PDP-7 (%s)  chain ok (%u segs), root inode ok\n",
                       (unsigned long long)at, p7.packing ? p7.packing : "rb09", p7.segs);
                printf("  mount.filsys -v pdp7 -o offset=%llu -o packing=%s %s /mnt\n",
                       (unsigned long long)at, p7.packing ? p7.packing : "rb09", image);
                found++;
            }
        }
    }

    close(fd);
    return found ? 0 : 1;
}

int main(int argc, char **argv) {
    return run(argc, argv);
}
