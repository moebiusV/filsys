/* Copyright (C) 2026 David Walther */
/* SPDX-License-Identifier: ISC */
/* mount.filsys.c - mount a Research Unix filesystem image (PDP-11) as a FUSE
 * filesystem, selecting the on-disk edition at run time.
 *
 * This file is main(): argument parsing, image opening, and the integrity
 * check, shared by every FUSE adapter.  The callback bodies live in the
 * FUSE-free fuse_core.c; the adapters (fuseops_ll.c for libfuse 3's low-level
 * API, fuseops.c for the FUSE3 path API, fuseops_macos.c for macFUSE,
 * fuseops_openbsd.c for FUSE2) translate their callbacks onto it.
 *
 * One binary, every edition we care about (canonical -v names):
 *
 *     pdp7 v1 v6 v7 vax32 coherent xenix bsd29 bsd211
 *
 * pdp7 is the word-addressed PDP-7; v1/v2/v3 share one bitmap format; v4/v5/v6
 * are byte-identical (the V6 format); v7 is V7; vax32 is 32V (VAX, little-endian);
 * coherent is Mark Williams Coherent (V7 middle-endian, 64-entry free cache).
 *
 * The on-disk layout is the 1969 Thompson/Canaday/Ritchie design - a flat
 * i-list at a fixed offset, directories as ordinary files of 16-byte entries,
 * and device files - carried essentially unchanged from the PDP-7 through V6,
 * then widened in V7 (64-byte inode, 24-bit block numbers).  See filsys.5.
 *
 * Usage:
 *     mount.filsys -v <pdp7|v1|v6|v7|vax32|coherent|xenix|bsd29|bsd211> [-o offset=N[,version=N][,uid=N,gid=N,...]]
 *                    [-r] [-f] [-d] <image> <mountpoint>
 *     mount.filsys -v <pdp7|v1|v6|v7|vax32|coherent|xenix|bsd29|bsd211> [-o offset=N] -c <image>   # integrity check
 *
 * `-o offset=N` mounts a filesystem that lives at byte offset N within the
 * file (a partition of a larger disk image), instead of one at block 0.
 * `-o version=N` selects the edition (so `mount -t filsys` can pass it in `-o`
 * rather than `-v`, which mount(8) has no generic way to supply).
 * `-o uid=N,gid=N` override the reported ownership (default: the mounting
 * user, so a nested mount point is writable).  `-o packing=NAME` selects the
 * PDP-7 word container codec (rb09|packed18|rim) when mounting a non-simh
 * dump.  Any other -o option is passed through to FUSE (e.g. allow_other).
 * Installed as sbin/mount.filsys, so `mount -t filsys device dir -o
 * version=7,offset=N` works.
 */
#include <config.h>
#include "ffs.h"
#include "filsys.h"
#include "filsys_ops.h"
#include "fuse_core.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#ifdef __DragonFly__
#include <sys/param.h>
#endif

#include <skalibs/sgetopt.h>
#include <skalibs/stralloc.h>

static void usage(const char *p) {
    fprintf(stderr,
            "usage: %s -v <%s> [-o offset=N[,version=N][,packing=NAME][,arch=NAME][,uid=N][,gid=N]]\n"
            "                [-o slice=N][,label=KIND][,owners=disk][,noperm][,system=NAME] [-r] [-f] [-d] [-F]\n"
            "                <image> <mountpoint>\n"
            "       %s -v <edition> [-o offset=N] -c <image>   # integrity check\n",
            p, filsys_editions_usage(), p);
}

/* The -o options passed through to FUSE, always terminated. */
static stralloc fuse_opts = STRALLOC_ZERO;

static void add_opt(const char *opt)
{
    if (fuse_opts.len)
        fuse_opts.len--;
    if ((fuse_opts.len && !stralloc_catb(&fuse_opts, ",", 1)) ||
        !stralloc_cats(&fuse_opts, opt) || !stralloc_0(&fuse_opts)) {
        fprintf(stderr, "mount.filsys: out of memory\n");
        exit(2);
    }
}

/* A user or group number: digits only.  0 or -1. */
static int parse_id(const char *s, int *out)
{
    char *end = NULL;
    errno = 0;
    unsigned long v = *s >= '0' && *s <= '9' ? strtoul(s, &end, 10) : 0;
    if (!end || *end || errno || v > INT_MAX)
        return -1;
    *out = (int)v;
    return 0;
}

int main(int argc, char *argv[]) {
    int ver = FILSYS_UNIX, readonly = 0, foreground = 0, debug = 0, check = 0, force = 0;
    int no_lock = 0, offset_set = 0, slice = FILSYS_SLICE_NONE;
    uint64_t offset = 0;
    int uid = -1, gid = -1;   /* -1 = report as the mounting user */
    int disk_owners = 0, noperm = 0;
    const char *system_name = NULL;     /* -o system=: of the UFS systems, this one */
    unsigned systems = 0;               /* those the volume could be from */
    char *packing = NULL; /* PDP-7 word container codec (rb09|packed18|rim); strdup'd, owned */
    char *label = NULL;   /* the disk-label kind named (label.c), or NULL: found; owned */
    char *arch = NULL;    /* CPU arch: overrides the edition's byte order (3b2/68k = BE); owned */
    filsys_geom_t geom = {0, -1, NULL}; /* V8-family -o blocksize/freemap/byteorder overrides */
    int c;

    /* getopt, not a hand-rolled loop, so the mount(8) argument order
     * `mount.filsys image dir -o opts` parses (GNU getopt permutes operands to
     * the front, so trailing options are fine). */
    if (!stralloc_0(&fuse_opts)) {
        fprintf(stderr, "mount.filsys: out of memory\n");
        return 2;
    }
    const char *operand[2] = {NULL, NULL};
    int noperand = 0;
    subgetopt l = SUBGETOPT_ZERO;
    char const *const *args = (char const *const *)argv;
    for (;;) {
        c = subgetopt_r(argc, args, ":v:o:rfdcF", &l);
        if (c == -1) {
            /* after "--" there are only operands */
            int rest = l.ind > 1 && !strcmp(args[l.ind - 1], "--");
            if (l.ind >= argc)
                break;
            do {
                if (noperand < 2)
                    operand[noperand] = args[l.ind];
                noperand++;
                l.ind++;
            } while (rest && l.ind < argc);
            if (l.ind >= argc)
                break;
            continue;
        }
        switch (c) {
        case 'v': {
            int v = filsys_parse_edition(argv[0], l.arg);
            if (v < 0) {
                usage(argv[0]);
                return 2;
            }
            ver = v;
            break;
        }
        case 'o': {
            char *opts = strdup(l.arg);
            int bad = 0;
            char *save = NULL;
            for (char *tok = strtok_r(opts, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
                if (!strncmp(tok, "offset=", 7)) {
                    char *end = NULL;
                    offset = strtoull(tok + 7, &end, 0);
                    offset_set = 1;
                    if (!end || *end) { bad = 1; break; }
                } else if (!strncmp(tok, "slice=", 6)) {
                    char *end = NULL;
                    long v = strtol(tok + 6, &end, 10);
                    if (end == tok + 6 || *end || v < 0 || v >= FILSYS_NSLICE) bad = 1;
                    else slice = (int)v;
                } else if (!strncmp(tok, "label=", 6)) {
                    free(label);
                    label = strdup(tok + 6);     /* copy: opts is freed below */
                } else if (!strncmp(tok, "version=", 8)) {
                    int v = filsys_edition_by_name(tok + 8);
                    if (v < 0) bad = 1; else ver = v;
                } else if (!strncmp(tok, "uid=", 4)) {
                    if (parse_id(tok + 4, &uid)) bad = 1;
                } else if (!strncmp(tok, "gid=", 4)) {
                    if (parse_id(tok + 4, &gid)) bad = 1;
                } else if (!strncmp(tok, "owners=", 7)) {
                    if (!strcmp(tok + 7, "disk"))         disk_owners = 1;
                    else if (!strcmp(tok + 7, "mounter")) disk_owners = 0;
                    else bad = 1;
                } else if (!strncmp(tok, "system=", 7)) {
                    system_name = strdup(tok + 7);   /* copy: opts is freed below */
                } else if (!strcmp(tok, "noperm")) {
                    noperm = 1;
                } else if (!strncmp(tok, "packing=", 8)) {
                    packing = strdup(tok + 8);   /* copy: opts is freed below */
                } else if (!strncmp(tok, "arch=", 5)) {
                    arch = strdup(tok + 5);      /* copy: opts is freed below */
                } else if (!strncmp(tok, "blocksize=", 10)) {
                    char *end = NULL;
                    geom.blocksize = (uint32_t)strtoul(tok + 10, &end, 0);
                    if (!end || *end) bad = 1;
                } else if (!strncmp(tok, "freemap=", 8)) {
                    if (!strcmp(tok + 8, "list"))       geom.freemap = FILSYS_FREEMAP_LIST;
                    else if (!strcmp(tok + 8, "bitmap")) geom.freemap = FILSYS_FREEMAP_BITMAP;
                    else bad = 1;
                } else if (!strncmp(tok, "bitmap=", 7)) {
                    if (!strcmp(tok + 7, "super"))      geom.freemap = FILSYS_FREEMAP_BITMAP;
                    else if (!strcmp(tok + 7, "blocks")) geom.freemap = FILSYS_FREEMAP_BIGMAP;
                    else bad = 1;
                } else if (!strncmp(tok, "byteorder=", 10)) {
                    geom.byteorder = strdup(tok + 10); /* copy: opts is freed below */
                } else if (!strcmp(tok, "no_lock")) {
                    no_lock = 1;   /* skip the advisory RW lock (debugging) */
                } else if (!strcmp(tok, "ro")) {
                    readonly = 1;   /* as -r: nothing of the image is written */
                } else {
                    /* pass anything else through to FUSE (allow_other, ...) */
                    add_opt(tok);
                }
            }
            free(opts);
            if (bad) { usage(argv[0]); return 2; }
            break;
        }
        case 'r': readonly = 1; break;
        case 'f': foreground = 1; break;
        case 'd': debug = 1; break;
        case 'c': check = 1; break;
        case 'F': force = 1; break;   /* open despite a bad superblock magic */
        default:
            fprintf(stderr, "%s: %s -- '%c'\n", argv[0],
                    c == ':' ? "option requires an argument" : "invalid option", l.problem);
            usage(argv[0]);
            return 2;
        }
    }
    if (check && noperand != 1) { fprintf(stderr, "usage: %s -c <image>\n", argv[0]); return 2; }
    if (!check && noperand != 2) { usage(argv[0]); return 2; }
    if ((slice != FILSYS_SLICE_NONE || label) && offset_set) {
        fprintf(stderr, "%s: slice= and label= cannot be combined with offset=\n", argv[0]);
        return 2;
    }
    const char *image = operand[0];
    const char *mountpoint = check ? NULL : operand[1];

    /* A disk label (label.c) names the slices: check a named slice exists, or
     * with none named find the one slice holding a filesystem.  offset= means
     * the flat image and skips the label. */
    if (!offset_set) {
        int lfd = open(image, O_RDONLY);
        if (lfd < 0) {
            fprintf(stderr, "%s: %s: %s\n", argv[0], image, strerror(errno));
            return 1;
        }
        const char *why = NULL;
        int lrc = filsys_label_pick(lfd, label, ver, &slice, &why);
        close(lfd);
        if (lrc) {
            fprintf(stderr, "%s: %s: %s\n", argv[0], image, why ? why : strerror(-lrc));
            return 1;
        }
    }

    /* Autodetect: `-v unix` (or an omitted -v) and `-v v10` resolve the edition
     * and geometry by probing; an explicit `-o` override still wins. */
    int det_ver = ver;
    filsys_detect_t tied;       /* what detection left, when -v named nothing */
    memset(&tied, 0, sizeof tied);
    if (ver == FILSYS_UNIX || ver == FILSYS_V10) {
        int dfd = open(image, O_RDONLY);
        if (dfd < 0) {
            fprintf(stderr, "%s: %s: %s\n", argv[0], image, strerror(errno));
            return 1;
        }
        uint64_t sz = 0;
        if (filsys_dev_size(dfd, &sz) != 0) {
            fprintf(stderr, "%s: cannot size %s\n", argv[0], image);
            close(dfd);
            return 1;
        }
        filsys_detect_t det;
        const char *why = NULL;
        int drc = filsys_detect_slice(&det, dfd, offset, sz, slice, label, ver, &why);
        close(dfd);
        if (drc != 0) {
            fprintf(stderr, "%s: cannot determine filesystem edition for %s: %s\n",
                    argv[0], image, why ? why : "no match");
            if (debug && filsys_detect_near_misses()[0])
                fprintf(stderr, "%s: %s\n", argv[0], filsys_detect_near_misses());
            return 1;
        }
        if (ver == FILSYS_UNIX)
            (void)filsys_survey(&det, image, offset, slice, label);
        systems = det.systems;
        if (ver == FILSYS_UNIX)
            tied = det;
        if (!arch && det.arch)
            arch = strdup(det.arch);
        det_ver = det.edition;
        if (det.blocksize && !geom.blocksize)   geom.blocksize = det.blocksize;
        if (det.freemap >= 0 && geom.freemap < 0) geom.freemap = det.freemap;
        if (det.byteorder && !geom.byteorder)   geom.byteorder = strdup(det.byteorder);
        if (det.packing && !packing)            packing = strdup(det.packing);
    } else if (!force) {
        /* Wrong-edition guard: a concrete -v skips autodetection, so probe with
         * it as the filter and catch a mis-decoded volume before a read-write
         * mount silently corrupts it.  Read-only mounts and -c warn and proceed;
         * a read-write mount of the wrong edition is refused.  (-F skips this,
         * as it skips the magic check below.) */
        int dfd = open(image, O_RDONLY);
        if (dfd < 0) {
            fprintf(stderr, "%s: %s: %s\n", argv[0], image, strerror(errno));
            return 1;
        }
        uint64_t sz = 0;
        if (filsys_dev_size(dfd, &sz) != 0) {
            fprintf(stderr, "%s: cannot size %s\n", argv[0], image);
            close(dfd);
            return 1;
        }
        filsys_detect_t det;
        const char *why = NULL;
        int drc = filsys_detect_slice(&det, dfd, offset, sz, slice, label, ver, &why);
        close(dfd);
        if (drc != 0) {
            if (readonly || check)
                fprintf(stderr, "%s: warning: %s: %s\n", argv[0], image,
                        why ? why : "no filesystem recognised");
            else {
                fprintf(stderr, "filsys: %s: %s\n", image,
                        why ? why : "no filesystem recognised");
                return 1;
            }
        } else if (det.systems & (det.systems - 1)) {
            const int chosen = det.edition;
            (void)filsys_survey(&det, image, offset, slice, label);
            if (det.edition == chosen) {
                systems = det.systems;
                det.neditions = 0;
                filsys_tell_alike(&det, argv[0], image, system_name ? NULL : "-o system=");
            }
        }
    }

    if (disk_owners && (uid >= 0 || gid >= 0)) {
        fprintf(stderr, "%s: -o owners=disk cannot be combined with uid= or gid=\n", argv[0]);
        return 2;
    }
    if (noperm)
        readonly = 1;     /* with no permission checks, nothing may be written */

    filsys_t *k = NULL;
    const char *errmsg = NULL;
#ifdef __DragonFly__
#if __DragonFly_version < 600600
    /* DragonFly 6.4's FUSE has writing switched off, while create and mkdir
     * still arrive: a read-write mount would leave empty files on the disk. */
    if (!readonly) {
        fprintf(stderr, "%s: this kernel cannot write to FUSE filesystems: "
                "mounting read-only\n", argv[0]);
        readonly = 1;
    }
#endif
#endif
    if (!readonly && !check && filsys_getformat(det_ver).nowrite) {
        fprintf(stderr, "%s: filsys does not write %s yet: mounting read-only\n",
                argv[0], filsys_getformat(det_ver).name);
        readonly = 1;
    }
    /* a tie is mounted only where the wrong choice could do no harm */
    if (filsys_refuse_tie(&tied, !readonly && !check, argv[0], image))
        return 1;
    filsys_tell_alike(&tied, argv[0], image, system_name ? NULL : "-o system=");
    int rc = filsys_open_disk(&k, det_ver, image, readonly || check, offset,
                              uid >= 0 ? (uid_t)uid : getuid(),
                              gid >= 0 ? (gid_t)gid : getgid(), packing, arch,
                              force, &geom, no_lock, &errmsg, slice, label);
    free(packing);
    free(label);
    free(arch);
    free(geom.byteorder);
    if (rc) {
        fprintf(stderr, "filsys: cannot open %s: %s\n", image,
                errmsg ? errmsg : strerror(-rc));
        return 1;
    }

    /* the system asked for, or the only one the whole walk left */
    if (system_name) {
        int src = filsys_choose_system(k, system_name);
        if (src) {
            fprintf(stderr, "%s: %s: system=%s: %s\n", argv[0], image, system_name,
                    src == -EPERM ? "the volume's format rules it out"
                                  : "no such system, or not a UFS volume");
            (void)filsys_close(k);
            return 1;
        }
    } else if (systems && !(systems & (systems - 1))) {
        char one[16];
        ffs_systems_text(systems, one, sizeof one);
        (void)filsys_choose_system(k, one);
    }

    if (check) {
        int crc = filsys_check(k);
        int cl = filsys_close(k);
        if (cl)
            fprintf(stderr, "filsys: final flush failed: %s\n", strerror(-cl));
        return (crc == 0 && cl == 0) ? 0 : 1;
    }

    filsys_set_disk_owners(k, disk_owners);
    if (readonly) {
        add_opt("ro");
    }
    /* Let the kernel enforce the mode bits returned by getattr, so -o allow_other
     * honours them instead of granting blanket access.  A mount option, not a
     * fuse_config field, so it works on both FUSE2 and FUSE3. */
    if (!noperm) {
        add_opt("default_permissions");
    }
#ifdef __DragonFly__
    /* DragonFly 6.4's kernel copies the subtype in even when none was given,
     * and fails the mount with EFAULT: always give one. */
    if (!strstr(fuse_opts.s, "subtype=")) {
        add_opt("subtype=filsys");
    }
#endif
#if !defined(__OpenBSD__)
    /* The disk's own owners, or no checks: a setuid-root file or a device
     * node of an old disk must not become a live one here. */
    if (disk_owners || noperm) {
#if defined(__FreeBSD__) || defined(__MidnightBSD__)
        /* mount_fusefs has no nodev and refuses the mount for it; devices
         * work only on devfs there. */
        add_opt("nosuid");
#else
        add_opt("nosuid,nodev");
#endif
    }
#endif

    fuse_mount_t mount;
    memset(&mount, 0, sizeof mount);
    mount.fs = k;
    mount.noperm = noperm;

    fuse_ctx_t ctx;
    ctx.fs = k;
    ctx.mount = &mount;
    ctx.uid = uid >= 0 ? (uid_t)uid : getuid();
    ctx.gid = gid >= 0 ? (gid_t)gid : getgid();

    fuse_mount_opts_t mopts;
    mopts.argv0 = argv[0];
    /* Absolute: illumos refuses a relative one, and going into the background
     * changes directory before the unmount.  Left as given if it will not
     * resolve, for libfuse to report. */
    char *absolute = realpath(mountpoint, NULL);
    mopts.mountpoint = absolute ? absolute : mountpoint;
    mopts.foreground = foreground;
    mopts.debug = debug;
    mopts.fuse_opts = fuse_opts.s;
    mopts.own_files = !disk_owners && uid < 0 && gid < 0;

    rc = fuse_run(&ctx, &mopts);
    free(absolute);

    int cl = filsys_close(k);
    if (cl) {
        fprintf(stderr, "filsys: final flush failed: %s\n", strerror(-cl));
        if (rc == 0)
            rc = 1;
    }
    return rc;
}
