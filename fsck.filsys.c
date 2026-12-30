/* Copyright (C) 2026 David Walther */
/* SPDX-License-Identifier: ISC */
/* fsck.filsys.c - check and repair a Research Unix (PDP-7 through 32V)
 * filesystem on a disk image.
 *
 * Usage:
 *     fsck.filsys [-v <pdp7|v1|v6|v7|vax32|coherent|xenix|bsd29|bsd211>] [-o block] [-P packing] [-s] [-r] [-p] [-f] [-n] image
 *     fsck.filsys [-v <edition>] [-o block] -N ino image
 *     fsck.filsys [-v <edition>] [-o block] -C ino image
 *
 * A Research Unix disk image holds one or more filesystems ("partitions"); the
 * partition table is compiled into the kernel, not stored on the disk.  So by
 * default fsck.filsys checks the filesystem at block 0.  -o selects a different
 * block offset.
 *
 * -v selects the edition: pdp7 (the word-addressed PDP-7), v1/v2/v3 (First
 * through Third Edition, one bitmap format), v4/v5/v6 (the V6 format,
 * byte-identical), v7 (V7), vax32 (V7 for the VAX), coherent (Mark Williams Co.).
 * The default is v7.  (V7 had no single fsck -- it used icheck(8) +
 * dcheck(8); the check folds both in.)
 *
 * -s rebuilds the free list from the block scan (icheck -s), the standard
 * repair after restor(8), which does not rebuild the free list.  V7/V6 and
 * PDP-7 rebuild their free list; V1 rebuilds its free map.
 * -r resolves duplicate blocks (salv -a): each duplicate is copied to a fresh
 * block and the second reference re-pointed, then the free list is rebuilt.
 * Every edition.
 * -p preens: fixes the safe subset without prompting (unreferenced inodes are
 * reconnected to lost+found, link counts corrected, blocks missing from or
 * doubly-listed in the free map reconciled).  Every edition.
 * -y answers yes to every repair question (like -p, but for the whole safe set).
 * -i prompts on standard input before each repair (interactive; otherwise fsck
 * is a batch check).  Every edition.
 * -f forces a check even when the superblock is marked clean (V6/V7 only).
 * -n report only, change nothing (the default; explicit, and refused together
 * with the modifying flags -s/-r/-p/-i/-y/-C).
 * -N ino prints the pathname(s) of an inode (ncheck).  Every edition.
 * -C ino zeroes an inode (clri).  Every edition.
 */
#include <config.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>

#include "ffs.h"
#include "filsys.h"
#include "filsys_ops.h"
#include "filsys_sandbox.h"
#include "badblocks_list.h"
#include "filsys_getopt.h"
#include "v1fs.h"
#include "v7fs.h"
#include "pdp7fs.h"

/* An option's number: digits only (decimal, or 0x and 0 prefixes), or exit. */
static unsigned long long number(const char *what, const char *s,
                                 unsigned long long max)
{
    char *end = NULL;
    errno = 0;
    unsigned long long v = *s >= '0' && *s <= '9' ? strtoull(s, &end, 0) : 0;
    if (!end || *end || errno || v > max) {
        fprintf(stderr, "fsck.filsys: bad %s '%s'\n", what, s);
        exit(2);
    }
    return v;
}

/* Parse a -g geometry spec ("blocksize=4096,freemap=bitmap,byteorder=be") into a
 * filsys_geom_t.  Returns 0, or -1 with *errmsg set. */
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

/* -v is optional: without it the edition is detected, as with -v unix. */
static int usage(const char *prog) {
    fprintf(stderr,
        "usage: %s [-v edition] [-o block] [-S slice] [-L label] [-P packing] [-a arch] [-g geom] [-s] [-r] [-p] [-i] [-y] [-f] [-F] [-n] [-l badlist] [-c] [-T system] image\n"
        "       %s [-v edition] [-o block] -N ino image\n"
        "       %s [-v edition] [-o block] -C ino image\n"
        "  editions: %s (default: detect)\n", prog, prog, prog,
        filsys_editions_usage());
    return 2;
}

/* The program, under the name `prog` (fsck.filsys, or OpenBSD's fsck_unixfs,
 * whose main maps the status to fsck(8)'s).  Returns 0 (clean, or repaired),
 * 1 (problems found, not all repaired), 2 (a usage or operational error)
 * or 3 (problems found, and all of them repaired: the disk is clean now). */
int fsck_filsys(const char *prog, int argc, char **argv)
{
    const char *path;
    uint64_t offblock = 0;
    int edition = FILSYS_UNIX;   /* default: autodetect (-v unix); -v names one */
    unsigned long long sbsector = 0;
    int salvage = 0, resolve = 0, ncheck = 0, clri = 0, nochange = 0;
    int preen = 0, force = 0, yes = 0, ask = 0, force_arch = 0;
    uint32_t ino = 0;
    const char *packing = NULL;   /* PDP-7 word container codec */
    const char *arch = NULL;      /* CPU arch: overrides the edition's byte order */
    const char *geom_spec = NULL; /* -g: V8-family blocksize/freemap/byteorder */
    int slice = FILSYS_SLICE_NONE; /* -S: slice of a labelled disk */
    const char *label = NULL;      /* -L: its kind of label, or NULL: found */
    int off_set = 0;
    const char *badfile = NULL;   /* -l: a bad-block list to add */
    const char *system_name = NULL;   /* -T: of the UFS systems, this one */
    int scan = 0;                 /* -c: read every block, add the unreadable */
    int c;
    subgetopt l = SUBGETOPT_ZERO;
    char const *const *args = (char const *const *)argv;
    char const *operand[1] = {NULL};
    int noperand = 0;

    while ((c = filsys_getopt(argc, args, ":v:o:S:L:srpfinN:C:yP:a:Fg:l:cb:T:",
                              &l, operand, 1, &noperand)) != -1) {
        switch (c) {
        case 'v':
            edition = filsys_parse_edition(prog, l.arg);
            if (edition < 0)
                return 2;
            break;
        case 'o':
            offblock = number("block offset", l.arg, INT64_MAX / 512);
            off_set = 1;
            break;
        case 'L':
            label = l.arg;
            break;
        case 'S': {
            char *end = NULL;
            long v = strtol(l.arg, &end, 10);
            if (end == l.arg || *end || v < 0 || v >= FILSYS_NSLICE) {
                fprintf(stderr, "fsck.filsys: bad slice '%s'\n", l.arg);
                return 2;
            }
            slice = (int)v;
            break;
        }
        case 'b':
            /* BSD's: a sector of the volume holding a superblock copy */
            sbsector = number("superblock sector", l.arg, INT64_MAX / 512);
            break;
        case 's':
            salvage = 1;
            break;
        case 'p':
            preen = 1;
            break;
        case 'f':
            force = 1;
            break;
        case 'r':
            resolve = 1;
            break;
        case 'i':
            ask = 1;
            break;
        case 'n':
            nochange = 1;
            break;
        case 'y':
            yes = 1;
            break;
        case 'T':
            system_name = l.arg;
            break;
        case 'l':
            badfile = l.arg;
            break;
        case 'c':
            scan = 1;
            break;
        case 'N':
            ncheck = 1;
            ino = (uint32_t)number("inode number", l.arg, UINT32_MAX);
            break;
        case 'C':
            clri = 1;
            ino = (uint32_t)number("inode number", l.arg, UINT32_MAX);
            break;
        case 'P':
            packing = l.arg;
            break;
        case 'a':
            arch = l.arg;
            break;
        case 'F':
            force_arch = 1;   /* open despite a bad superblock magic */
            break;
        case 'g':
            geom_spec = l.arg;
            break;
        default:
            filsys_badopt(prog, c, &l);
            return usage(prog);
        }
    }
    if (noperand == 0) {
        return usage(prog);
    }
    path = operand[0];
    filsys_sandbox(path, !nochange, badfile, 1);

    /* A disk label names the slices (label.c): check a named -S exists, or
     * with none named find the one slice holding a filesystem.  -o means the
     * flat image and skips the label. */
    if ((slice != FILSYS_SLICE_NONE || label) && off_set) {
        fprintf(stderr, "fsck.filsys: -S and -L cannot be combined with -o\n");
        return 2;
    }
    if (!off_set) {
        int lfd = open(path, O_RDONLY);
        if (lfd < 0) {
            fprintf(stderr, "fsck.filsys: %s: %s\n", path, strerror(errno));
            return 1;
        }
        const char *why = NULL;
        int lrc = filsys_label_pick(lfd, label, edition, &slice, &why);
        close(lfd);
        if (lrc) {
            fprintf(stderr, "fsck.filsys: %s: %s\n", path, why ? why : strerror(-lrc));
            return 1;
        }
    }
    int sliced = slice != FILSYS_SLICE_NONE;

    /* Autodetect: `-v unix` (or an omitted -v) and `-v v10` probe at byte
     * offblock * 512 (fsck's -o is a block number; 512 is the scanner's unit). */
    filsys_geom_t det_geom = {0, -1, NULL};
    int have_det_geom = 0;
    if (edition == FILSYS_UNIX || edition == FILSYS_V10) {
        int dfd = open(path, O_RDONLY);
        if (dfd < 0) {
            fprintf(stderr, "fsck.filsys: %s: %s\n", path, strerror(errno));
            return 1;
        }
        uint64_t sz = 0;
        if (filsys_dev_size(dfd, &sz) != 0) {
            fprintf(stderr, "fsck.filsys: cannot size %s\n", path);
            close(dfd);
            return 1;
        }
        filsys_detect_t det;
        const char *why = NULL;
        int drc = filsys_detect_slice(&det, dfd, offblock * 512, sz, slice,
                                      label, edition, &why);
        close(dfd);
        if (drc != 0) {
            fprintf(stderr, "fsck.filsys: cannot determine filesystem edition for %s: %s\n",
                    path, why ? why : "no match");
            return 1;
        }
        (void)filsys_survey_as(&det, path, offblock * 512, slice, label, edition);
        /* a tie is repaired only where the wrong choice could do no harm */
        if (edition == FILSYS_UNIX &&
            filsys_refuse_tie(&det, salvage || resolve || clri || preen || yes || ask ||
                                        ((badfile || scan) && !nochange),
                              "fsck.filsys", path))
            return 2;
        filsys_tell_alike(&det, "fsck.filsys", path, system_name ? NULL : "-T");
        /* the only system the survey left, as mount.filsys takes it */
        static char one[16];
        if (!system_name && det.systems && !(det.systems & (det.systems - 1))) {
            ffs_systems_text(det.systems, one, sizeof one);
            system_name = one;
        }
        if (!arch)
            arch = det.arch;
        edition = det.edition;
        det_geom.blocksize = det.blocksize;
        det_geom.freemap = det.freemap;
        det_geom.byteorder = det.byteorder ? strdup(det.byteorder) : NULL;
        have_det_geom = (edition == FILSYS_V8 || edition == FILSYS_V9 || edition == FILSYS_V10);
    } else if (!force_arch && !sbsector) {
        /* Wrong-edition guard: warn (never refuse) so a repair isn't applied to
         * a volume mis-decoded under the wrong -v.  fsck must still run on a
         * damaged volume under an explicit -v, so this only warns. */
        int dfd = open(path, O_RDONLY);
        if (dfd >= 0) {
            uint64_t sz = 0;
            if (filsys_dev_size(dfd, &sz) == 0) {
                filsys_detect_t det;
                const char *why = NULL;
                int drc = filsys_detect_slice(&det, dfd, offblock * 512, sz, slice,
                                              label, edition, &why);
                if (drc != 0)
                    fprintf(stderr, "fsck.filsys: warning: %s: %s\n", path,
                            why ? why : "no filesystem recognised");
                else if (det.edition == edition &&
                         !filsys_survey_as(&det, path, offblock * 512, slice, label,
                                           edition)) {
                    det_geom.blocksize = det.blocksize;
                    det_geom.freemap = det.freemap;
                    det_geom.byteorder = det.byteorder ? strdup(det.byteorder) : NULL;
                    have_det_geom = (edition == FILSYS_V8 || edition == FILSYS_V9 ||
                                     edition == FILSYS_V10);
                }
            }
            close(dfd);
        }
    }

    /* -s (salvage), -r (resolve dups), -N (ncheck) and -C (clri) all work on
     * every edition: V1 rebuilds its free map, PDP-7 its free list.  -i and -y
     * are repair modes, so they conflict with -n (report only). */
    if (nochange && (salvage || resolve || clri || preen || yes || ask)) {
        fprintf(stderr, "fsck.filsys: -n (no change) conflicts with -s/-r/-p/-i/-y/-C\n");
        return 2;
    }

    int mode = 0;
    if (salvage) mode |= FILSYS_CK_SALVAGE;
    if (preen)   mode |= FILSYS_CK_PREEN;
    if (force)   mode |= FILSYS_CK_FORCE;
    if (yes)     mode |= FILSYS_CK_YES;
    if (ask)     mode |= FILSYS_CK_ASK;
    /* A run that repairs and finds errors looks again, changing nothing: if
     * the disk is clean now, every problem found was repaired, and the
     * status says so (3; fsck.filsys's main reports it as 1, as always). */
    int repairing = mode & (FILSYS_CK_SALVAGE | FILSYS_CK_PREEN | FILSYS_CK_YES | FILSYS_CK_ASK);
    const int again = FILSYS_CK_FORCE | FILSYS_CK_QUIET;
    int repaired = 0;

    printf("%s:", path);
    if (sliced)
        printf(" (slice %d)", slice);
    else if (offblock)
        printf(" (offset block %llu)", (unsigned long long)offblock);
    printf("\n");

    /* V6, V1 and the PDP-7 open their own file below, past any slice. */
    if (sliced && (edition == FILSYS_V6 || edition == FILSYS_V1 || edition == FILSYS_PDP7)) {
        fprintf(stderr, "fsck.filsys: this edition cannot be checked in a slice\n");
        return 1;
    }

    if (sbsector && edition != FILSYS_UFS1 && edition != FILSYS_UFS2) {
        fprintf(stderr, "fsck.filsys: -b is for UFS; name the edition with -v\n");
        return 2;
    }

    if (edition == FILSYS_V6) {
        if (badfile || scan) {
            fprintf(stderr, "fsck.filsys: this edition has no bad-block inode for -l or -c\n");
            return 2;
        }
        int readonly = !(salvage || resolve || clri || preen || yes || ask);
        filsys_edition_t fs = {0};
        fs.desc = filsys_getformat(edition);
        if (filsys_fl_alloc(&fs, &fs.desc)) {
            fprintf(stderr, "%s: out of memory\n", path);
            return 1;
        }
        int rc = fs.desc.ops->open(&fs, path, readonly, &fs.desc, offblock * 512);
        if (rc < 0) {
            filsys_fl_free(&fs);
            fprintf(stderr, "%s: %s\n", path, strerror(-rc));
            return 1;
        }
        int err;
        if (ncheck)
            err = filsys_ncheck(&fs, ino);
        else if (clri)
            err = filsys_clri(&fs, ino);
        else if (resolve)
            err = filsys_resolve_dups(&fs);
        else {
            v7_check_t rep;
            err = v6_check(&fs, &rep, mode);
            repaired = err && repairing && v6_check(&fs, &rep, again) == 0;
        }
        int cl = fs.desc.ops->close(&fs);
        if (cl)
            fprintf(stderr, "%s: final flush failed: %s\n", path, strerror(-cl));
        filsys_fl_free(&fs);
        return cl ? 1 : err ? (repaired ? 3 : 1) : 0;
    }

    if (edition == FILSYS_V1) {
        if (badfile || scan) {
            fprintf(stderr, "fsck.filsys: this edition has no bad-block inode for -l or -c\n");
            return 2;
        }
        int readonly = !(salvage || resolve || clri || preen || yes || ask);
        filsys_edition_t fs = {0};
        fs.desc = filsys_getformat(edition);
        int rc = v1fs_open(&fs, path, readonly, &fs.desc, offblock * 512);
        if (rc < 0) {
            fprintf(stderr, "%s: %s\n", path, strerror(-rc));
            return 1;
        }
        int err;
        if (ncheck)
            err = filsys_ncheck(&fs, ino);
        else if (clri)
            err = filsys_clri(&fs, ino);
        else if (resolve)
            err = filsys_resolve_dups(&fs);
        else {
            v1_check_t rep;
            err = v1fs_check(&fs, &rep, mode);
            repaired = err && repairing && v1fs_check(&fs, &rep, again) == 0;
        }
        int cl = v1fs_close(&fs);
        if (cl)
            fprintf(stderr, "%s: final flush failed: %s\n", path, strerror(-cl));
        return cl ? 1 : err ? (repaired ? 3 : 1) : 0;
    }

    if (edition == FILSYS_PDP7) {
        if (badfile || scan) {
            fprintf(stderr, "fsck.filsys: this edition has no bad-block inode for -l or -c\n");
            return 2;
        }
        int readonly = !(salvage || resolve || clri || preen || yes || ask);
        filsys_edition_t fs = {0};
        fs.desc = filsys_getformat(edition);
        if (packing && !(fs.desc.word = filsys_word_codec_by_name(packing))) {
            fprintf(stderr, "fsck.filsys: unknown packing '%s'\n", packing);
            return 2;
        }
        int rc = p7fs_open(&fs, path, readonly, &fs.desc, offblock * 512);
        if (rc < 0) {
            fprintf(stderr, "%s: %s\n", path, strerror(-rc));
            return 1;
        }
        int err;
        if (ncheck)
            err = filsys_ncheck(&fs, ino);
        else if (clri)
            err = filsys_clri(&fs, ino);
        else if (resolve)
            err = filsys_resolve_dups(&fs);
        else {
            p7_check_t rep;
            err = p7fs_check(&fs, &rep, mode);
            repaired = err && repairing && p7fs_check(&fs, &rep, again) == 0;
        }
        int cl = p7fs_close(&fs);
        if (cl)
            fprintf(stderr, "%s: final flush failed: %s\n", path, strerror(-cl));
        return cl ? 1 : err ? (repaired ? 3 : 1) : 0;
    }

    int readonly = !(salvage || resolve || clri || preen || yes || ask ||
                     ((badfile || scan) && !nochange));
    filsys_edition_t fs = {0};
    fs.desc = filsys_getformat(edition);
    const char *errmsg = NULL;
    if (geom_spec) {
        filsys_geom_t geom = {0, -1, NULL};
        if (parse_geom(geom_spec, &geom, &errmsg)) {
            fprintf(stderr, "fsck.filsys: %s\n", errmsg ? errmsg : "bad geometry");
            return 2;
        }
        if (have_det_geom) {
            filsys_geom_t mine = geom;
            filsys_geom_fill(&geom, &det_geom);
            if (!mine.byteorder && geom.byteorder)
                geom.byteorder = strdup(geom.byteorder);    /* freed below */
        }
        int gerr = filsys_apply_geom(&fs.desc, edition, &geom, &errmsg);
        free(geom.byteorder);
        if (gerr) {
            fprintf(stderr, "fsck.filsys: %s\n", errmsg ? errmsg : "bad geometry");
            return 2;
        }
    } else if (have_det_geom) {
        int gerr = filsys_apply_geom(&fs.desc, edition, &det_geom, &errmsg);
        if (gerr) {
            fprintf(stderr, "fsck.filsys: %s\n", errmsg ? errmsg : "bad geometry");
            return 2;
        }
    }
    /* det_geom.byteorder is strdup'd by the -v unix/-v v10 detect path above and
     * freed here regardless of which geometry branch applied (the -g branch does
     * not own it).  Freeing NULL is a no-op for every other edition. */
    free(det_geom.byteorder);
    int rc = 0;
    if (sliced) {
        fs.readonly = readonly;
        fs.fd = open(path, readonly ? O_RDONLY : O_RDWR);
        if (fs.fd < 0) {
            fprintf(stderr, "fsck.filsys: %s: %s\n", path, strerror(errno));
            return 1;
        }
        fs.io = &filsys_io_file;
        fs.label = label;
        rc = filsys_label_bind(&fs, slice, &errmsg);
        if (rc) {
            close(fs.fd);
            fprintf(stderr, "fsck.filsys: %s: %s\n", path,
                    errmsg ? errmsg : strerror(-rc));
            return 1;
        }
    }
    if (fs.desc.nocheck) {
        if (sliced) {
            filsys_io_release(&fs);
            close(fs.fd);
        }
        fprintf(stderr, "fsck.filsys: %s: checking %s is not supported yet\n",
                path, fs.desc.name);
        return 2;
    }
    /* The byte order is told by the magic, sought where the superblock is
     * read from: with -b, as far from the usual place as the copy is. */
    uint64_t magic_base = offblock * 512;
    if (sbsector)
        magic_base += sbsector * 512 - (edition == FILSYS_UFS2 ? 65536 : 8192);
    rc = filsys_resolve_byteorder(&fs.desc, path, magic_base,
                                  arch, force_arch, &errmsg, sliced ? &fs : NULL);
    if (rc < 0) {
        if (sliced) {
            filsys_io_release(&fs);
            close(fs.fd);
        }
        fprintf(stderr, "fsck.filsys: %s: %s\n", path,
                errmsg ? errmsg : strerror(-rc));
        return 2;
    }
    if (filsys_fl_alloc(&fs, &fs.desc)) {
        if (sliced) {
            filsys_io_release(&fs);
            close(fs.fd);
        }
        fprintf(stderr, "%s: out of memory\n", path);
        return 2;
    }
    if (edition == FILSYS_UFS1 || edition == FILSYS_UFS2) {
        if (badfile || scan) {
            fprintf(stderr, "fsck.filsys: this edition has no bad-block inode for -l or -c\n");
            return 2;
        }
        fs.desc.repair = 1;
        if (sbsector) {
            fs.desc.sbat = sbsector * 512;
            mode |= FILSYS_CK_FORCE;    /* a copy says what it did when made */
        }
        /* the system named goes in before the open, which judges by it */
        int fl = system_name ? ffs_system_by_name(system_name) : 0;
        if (fl < 0) {
            fprintf(stderr, "fsck.filsys: %s: -T %s: no such system\n", path, system_name);
            filsys_fl_free(&fs);
            return 2;
        }
        fs.desc.system = (uint8_t)fl;
        rc = fs.desc.ops->open(&fs, path, readonly, &fs.desc, offblock * 512);
        if (rc < 0) {
            filsys_fl_free(&fs);
            if (rc == -EPERM && fs.ffs.ruled_out) {
                fprintf(stderr, "fsck.filsys: %s: -T %s: the volume's format rules it out\n",
                        path, system_name);
                return 2;
            }
            fprintf(stderr, "%s: %s\n", path, strerror(-rc));
            return 1;
        }
        int err;
        if (ncheck) {
            err = filsys_ncheck(&fs, ino);
        } else if (clri) {
            err = filsys_clri(&fs, ino);
        } else if (resolve) {
            err = filsys_resolve_dups(&fs);
        } else {
            filsys_check_t rep;
            err = filsys_check_common(&fs.desc, &fs, &rep, mode);
            repaired = err && repairing &&
                       filsys_check_common(&fs.desc, &fs, &rep, again) == 0;
            /* clean now, so it may be written to again */
            if (repairing && (!err || repaired) && fs.fmod &&
                fs.desc.ops->mark_clean(&fs) == 0)
                printf("marked clean\n");
        }
        int cl = fs.desc.ops->close(&fs);
        if (cl)
            fprintf(stderr, "%s: final flush failed: %s\n", path, strerror(-cl));
        filsys_fl_free(&fs);
        return cl ? 1 : err ? (repaired ? 3 : 1) : 0;
    }
    rc = v7fs_open(&fs, path, readonly, &fs.desc, offblock * 512);
    if (rc < 0) {
        filsys_fl_free(&fs);
        fprintf(stderr, "%s: %s\n", path, strerror(-rc));
        return 1;
    }

    int err = 0;
    if (badfile || scan) {
        /* e2fsck -l / -c: the bad blocks go into the bad-block inode first,
         * then the filesystem is checked as usual. */
        struct badblocks_list bl = { NULL, 0, 0 };
        if (badfile && badblocks_list_parse(badfile, &bl)) {
            v7fs_close(&fs);
            filsys_fl_free(&fs);
            return 2;
        }
        filsys_check_t brep;
        int brc = filsys_add_badblocks(&fs, bl.block, (uint32_t)bl.n, scan, nochange, &brep);
        badblocks_list_free(&bl);
        if (brc == -ENOTSUP) {
            v7fs_close(&fs);
            filsys_fl_free(&fs);
            return 2;
        }
        if (brc)
            err = 1;
    }
    if (ncheck) {
        err = filsys_ncheck(&fs, ino);
    } else if (clri) {
        err = filsys_clri(&fs, ino);
    } else if (resolve && edition == FILSYS_BSD211) {
        fprintf(stderr, "fsck.filsys: resolving duplicates is not supported on bsd211\n");
        v7fs_close(&fs);
        filsys_fl_free(&fs);
        return 2;
    } else if (edition == FILSYS_BSD211) {
        v7_check_t rep;
        err |= bsd211_check(&fs, &rep, mode);
        repaired = err && repairing && bsd211_check(&fs, &rep, again) == 0;
    } else if (resolve) {
        err = filsys_resolve_dups(&fs);
    } else {
        v7_check_t rep;
        err |= v7fs_check(&fs, &rep, mode);
        repaired = err && repairing && v7fs_check(&fs, &rep, again) == 0;
    }
    int cl = v7fs_close(&fs);
    if (cl)
        fprintf(stderr, "%s: final flush failed: %s\n", path, strerror(-cl));
    filsys_fl_free(&fs);
    return cl ? 1 : err ? (repaired ? 3 : 1) : 0;
}
