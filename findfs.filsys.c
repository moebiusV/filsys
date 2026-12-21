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
#include <fcntl.h>
#include <fcntl.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <sys/stat.h>

#include <skalibs/alloc.h>
#include <skalibs/buffer.h>
#include <skalibs/genalloc.h>
#include <skalibs/sgetopt.h>
#include <skalibs/strerr.h>
#include <skalibs/types.h>

#include "byteorder.h"
#include "filsys.h"
#include "filsys_ops.h"
#include "v7fs.h"
#include "pdp7fs.h"

enum { BSIZE = 512 };

/* ---- output --------------------------------------------------------------- */

static void outs(const char *s) {
    if (buffer_puts(buffer_1, s) < 0)
        strerr_diefu1sys(111, "write to standard output");
}

static void outu(unsigned long long v) {
    char fmt[UINT64_FMT];
    fmt[uint64_fmt(fmt, v)] = 0;
    outs(fmt);
}

static void done(void) {
    if (!buffer_flush(buffer_1))
        strerr_diefu1sys(111, "write to standard output");
}

/* As much of `s` as fits in `n` bytes with its terminator. */
static void copy(char *d, size_t n, const char *s) {
    size_t len = strnlen(s, n - 1);
    memcpy(d, s, len);
    d[len] = 0;
}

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

struct cand {
    uint64_t blk;
    uint64_t byte;
    char     class_desc[48];
    char     ed[16];
    char     note[48];
    uint16_t isz;
    filsys_bno_t fsz;
    uint32_t segs;
    int      root;
    int      bitmap;
    int      valid;
    uint64_t end;
    const char *why;
    int      drop;
    size_t   seq;          /* the order found in, which settles ties */
};

static genalloc cands_ga = GENALLOC_ZERO;   /* struct cand */

static void add_cand(uint64_t blk, uint64_t byte, const char *class, const char *note,
                     uint16_t isz, filsys_bno_t fsz, uint32_t segs, int root,
                     int bitmap, int valid, uint64_t end, const char *why) {
    struct cand c = { .blk = blk, .byte = byte, .isz = isz, .fsz = fsz,
                      .segs = segs, .root = root, .bitmap = bitmap,
                      .valid = valid, .end = end, .why = why,
                      .seq = genalloc_len(struct cand, &cands_ga) };
    copy(c.class_desc, sizeof c.class_desc, class);
    copy(c.ed, sizeof c.ed, canonical_token(class));
    copy(c.note, sizeof c.note, note ? note : "");
    if (!genalloc_append(struct cand, &cands_ga, &c))
        strerr_diefu1sys(111, "allocate memory");
}

static void print_cand(const char *image, const struct cand *c) {
    outs("found a "); outs(c->class_desc); outs(" filesystem");
    if (c->note[0]) {
        outs(" ("); outs(c->note); outs(")");
    }
    outs(" at block "); outu(c->blk); outs(" (byte "); outu(c->byte);
    outs("), isize="); outu(c->isz); outs(" fsize="); outu(c->fsz);
    if (c->bitmap)
        outs(", bitmap free list");
    else {
        outs(", chain ok ("); outu(c->segs); outs(" segs)");
    }
    if (c->root)
        outs(", root inode ok");
    outs("\n  mount.filsys -v "); outs(c->ed); outs(" -o offset="); outu(c->byte);
    outs(" "); outs(image); outs(" /mnt\n");
}

static void print_miss(const struct cand *c) {
    outs("fs @ block "); outu(c->blk); outs("  (byte "); outu(c->byte); outs(")  ");
    outs(c->class_desc);
    if (c->note[0]) {
        outs(" ("); outs(c->note); outs(")");
    }
    outs("  isize="); outu(c->isz); outs(" fsize="); outu(c->fsz);
    outs("  REJECTED: "); outs(c->why); outs("\n");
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
static int probe_one(const filsys_format_t *f, int fd, uint64_t base, int bsize,
                     uint64_t sz, filsys_probe_t *res) {
    filsys_edition_t st = {0};
    st.desc = filsys_getformat(f->edition);
    if (!st.desc.ops)
        return 0;
    st.fd = fd;
    st.io = &filsys_io_file;
    return st.desc.ops->probe(&st, &filsys_io_file, base, bsize, sz, res);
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
static int findfs_label(const char *image, const char *label, int only, int filter,
                        int verbose) {
    int fd = open(image, O_RDONLY);
    if (fd < 0) { strerr_warnsys(image); return 1; }
    filsys_edition_t ed;
    memset(&ed, 0, sizeof ed);
    ed.fd = fd;
    ed.io = &filsys_io_file;
    ed.label = label;
    const char *kind = NULL, *why = NULL;
    int mask = filsys_label_slices(&ed, &kind, &why);
    if (mask == -ENOENT && only == FILSYS_SLICE_NONE &&
        (!label || !strcmp(label, "none"))) {
        close(fd);
        return -1;
    }
    if (mask < 0) {
        strerr_warn("findfs.filsys: ", image, ": ",
                      mask == -ENOENT && !label ? "-S given, but the image has no disk label"
                                                : why ? why : "bad disk label");
        close(fd);
        return 1;
    }
    filsys_label_t lab;
    const char *lwhy = NULL;
    int floppy = filsys_label_read(fd, label, &lab, &lwhy) == 0 && lab.floppy;
    outs(kind); outs(" disk label"); outs(floppy ? " (floppy)" : ""); outs("\n");
    int found = 0;
    for (int s = 0; s < FILSYS_NSLICE; s++) {
        if (!(mask & (1 << s)) || (only != FILSYS_SLICE_NONE && s != only))
            continue;
        filsys_detect_t det;
        why = NULL;
        if (filsys_detect_slice(&det, fd, 0, 0, s, label, filter, &why) != 0) {
            if (verbose) {
                outs("slice "); outu((unsigned)s); outs("  REJECTED: ");
                outs(why ? why : "no filesystem"); outs("\n");
            }
            continue;
        }
        const char *name = filsys_getformat(det.edition).name;
        outs("found a "); outs(name); outs(" filesystem in slice "); outu((unsigned)s);
        if (det.byteorder) {
            outs(" ("); outs(det.byteorder); outs(")");
        }
        outs("\n  mount.filsys -v "); outs(name); outs(" -o slice="); outu((unsigned)s);
        if (label) {
            outs(",label="); outs(label);
        }
        outs(" "); outs(image); outs(" /mnt\n");
        found++;
    }
    close(fd);
    return found ? 0 : 1;
}

static int usage(void) {
    strerr_warn("usage: findfs.filsys [-v <edition>] [-s N] [-i] [-V] [-S slice] [-L label] <image>\n"
                  "  editions: ", filsys_editions_usage());
    return 2;
}

int main(int argc, char **argv) {
    int stride = 1, backtrace = 0, edition_filter = -1, verbose = 0;
    const char *image = NULL;
    int only = FILSYS_SLICE_NONE;
    const char *label = NULL;      /* -L: the kind of label, or NULL: found */
    subgetopt l = SUBGETOPT_ZERO;
    char const *const *args = (char const *const *)argv;
    for (;;) {
        int c = subgetopt_r(argc, args, ":v:s:iVS:L:", &l);
        if (c == -1) {
            /* operands may come before options, as with getopt(3) of the GNU
             * C library; after "--" there are only operands */
            if (l.ind >= argc)
                break;
            int ended = l.ind > 1 && !strcmp(argv[l.ind - 1], "--");
            if (!image)
                image = argv[l.ind];
            if (ended)
                break;
            l.ind++;
            continue;
        }
        switch (c) {
        case 'v':
            edition_filter = filsys_parse_edition("findfs.filsys", l.arg);
            if (edition_filter < 0)
                return 2;
            break;
        case 's': {
            uint64_t v = 0;
            size_t n = uint64_scan(l.arg, &v);
            if (!n || l.arg[n] || v < 1 || v > 1 << 30) {
                strerr_warn("findfs.filsys: bad stride '", l.arg, "'");
                return 2;
            }
            stride = (int)v;
            break;
        }
        case 'i': backtrace = 1; break;
        case 'V': verbose = 1; break;
        case 'L': label = l.arg; break;
        case 'S': {
            uint64_t v = 0;
            size_t n = uint64_scan(l.arg, &v);
            if (!n || l.arg[n] || v >= FILSYS_NSLICE) {
                strerr_warn("findfs.filsys: bad slice '", l.arg, "'");
                return 2;
            }
            only = (int)v;
            break;
        }
        default: {
            /* worded as getopt(3) words it */
            char opt[2] = { (char)l.problem, 0 };
            strerr_warn(argv[0], c == ':' ? ": option requires an argument -- '"
                                          : ": invalid option -- '", opt, "'");
            return usage();
        }
        }
    }
    if (!image || stride < 1)
        return usage();

    int lrc = findfs_label(image, label, only,
                           edition_filter < 0 ? FILSYS_UNIX : edition_filter, verbose);
    if (lrc >= 0) {
        done();
        return lrc;
    }

    int fd = open(image, O_RDONLY);
    if (fd < 0) { strerr_warnsys(image); return 1; }
    uint64_t sz = 0;
    if (filsys_dev_size(fd, &sz) || sz < BSIZE) { strerr_warn("cannot size image"); return 1; }
    uint64_t nblocks = sz / BSIZE;
    uint8_t *sb_buf = alloc(8192);
    if (!sb_buf) { strerr_warn("out of memory"); return 1; }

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
                        add_cand(base512, base, res.class, res.note, res.isize, res.fsize, res.segs,
                                 strcmp(res.class, "v4, v5, v6 or usgpg3") != 0,
                                 res.bitmap, 1, de, NULL);
                        if (de > skip_end)
                            skip_end = de;
                        if (pass == 0)
                            strong_hit = 1;
                        found++;
                    } else if (r == 2 && matches(edition_filter, res.class)) {
                        add_cand(base512, base, res.class, res.note, res.isize, res.fsize, 0,
                                 0, res.bitmap, 0, 0, res.why);
                        found++;
                    }
                }
            }
        }

        /* inode-table backtrace: is block base+2 the first i-list block of a
         * filesystem whose (damaged) superblock sits at base+1? */
        if (backtrace && base + 2 * (uint64_t)BSIZE <= sz &&
            filsys_pread(fd, sb_buf, BSIZE, base + 2 * BSIZE) == BSIZE &&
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
                outs("fs @ block "); outu(base512); outs("  (byte "); outu(base);
                outs(")  "); outs(res.class); outs("  isize="); outu(res.isize);
                outs(" fsize="); outu(res.fsize); outs("   [via inode backtrace]\n");
                found++;
            }
        }
    }
    alloc_free(sb_buf);

    emit(image, verbose);

    /* PDP-7 (V0): word-addressed, at a fixed surface offset, so it never lands in
     * the byte-aligned block scan above.  p7_probe tries all three codecs at both
     * surfaces itself. */
    {
        filsys_edition_t st = {0};
        st.desc = filsys_getformat(FILSYS_PDP7);
        st.fd = fd;
        st.io = &filsys_io_file;
        filsys_probe_t res;
        memset(&res, 0, sizeof res);
        if (st.desc.ops->probe(&st, &filsys_io_file, 0, 0, sz, &res) == 1 &&
            matches(edition_filter, res.class)) {
            const char *packing = res.packing ? res.packing : "rb09";
            outs("fs @ byte "); outu(res.base); outs("  PDP-7 ("); outs(packing);
            outs(")  chain ok ("); outu(res.segs); outs(" segs), root inode ok\n");
            outs("  mount.filsys -v pdp7 -o offset="); outu(res.base);
            outs(" -o packing="); outs(packing); outs(" "); outs(image); outs(" /mnt\n");
            found++;
        }
    }

    close(fd);
    done();
    return found ? 0 : 1;
}
