/* Copyright (C) 2026 David Walther */
/* SPDX-License-Identifier: ISC */
/* disklabel.filsys.c - print or write the disk label of a disk image.
 *
 * Usage:
 *     disklabel.filsys [-L kind] image
 *     disklabel.filsys -t kind [-g cyls/heads/sectors] -s slice:start[:size[:type]]... image
 *     disklabel.filsys -d description image
 *     disklabel.filsys -a entry|none image
 *     (-b bootfile with -t or -d: the boot code, where the kind keeps it)
 *     disklabel.filsys -k [-L kind | [-g c/h/s] -s slice:start[:size]...] /dev/rvnd0c
 *
 * With no -t it prints the label the library finds (the kinds of label.c),
 * or with -L the label of that kind, overriding autodetection,
 * and the command that would write it again.  With -t it writes a label of
 * that kind (unixpc, 3b2, smi, bsd211, next, vtoc, solaris, freebsd, dragonfly, openbsd,
 * netbsd, bsd, mbr).  start and size are 512-byte
 * sectors, or tracks with a `t` suffix, or cylinders with `c` (both need
 * -g).  An empty size runs the slice to the next one or to the end of the
 * disk.  A missing image is created at the size of its geometry; for the
 * UNIX PC label, one smaller than its geometry is grown.  The label is the whole job: mkfs.filsys
 * -S then makes a filesystem in a slice.  -d writes the UNIX PC label its
 * iv(1M) would from one of its disk descriptions (unixpc_iv.h); -d list
 * names them.
 *
 * -k (OpenBSD) puts the slices of the label it finds (or of the -s slices,
 * for a disk whose partitions were in its driver, not on it) into the
 * OpenBSD disklabel the kernel keeps for the disk in memory, each typed for
 * the edition found in it, so that mount_unixfs, fsck_unixfs and
 * disklabel(8) see them as partitions (/dev/vnd0d).  The disk is not
 * written.
 */
#include <config.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <skalibs/stralloc.h>

#include "filsys_sandbox.h"
#include "filsys.h"
#include "unixpc.h"
#include "filsys_ops.h"
#include "filsys_getopt.h"

static const char *prog = "disklabel.filsys";

static const char usage[] =
    "usage: disklabel.filsys [-L kind] image\n"
    "       disklabel.filsys -t kind [-g cyls/heads/sectors]\n"
    "                        -s slice:start[:size[:type]] ... image\n"
    "       disklabel.filsys -d iv-description image   (-d list: the descriptions)\n"
    "       disklabel.filsys -a entry|none image\n"
    "       disklabel.filsys -k [-L kind | -s slice:start[:size] ...] /dev/rvnd0c\n"
    "  -b bootfile with -t or -d: boot code, where the kind of label keeps it\n"
    "  -a: the MBR's active partition, entry 1 to 4, or none; alone or with -t\n"
    "  -k: the slices as partitions of OpenBSD's in-core disklabel\n"
    "  start and size are sectors of the disk, or tracks (12t) or cylinders (3c)\n"
    "  -L kind: read the label as this kind, not the kind found\n"
    "  kinds: unixpc 3b2 smi bsd211 next vtoc solaris freebsd dragonfly openbsd netbsd bsd mbr\n";

/* The usage, under the name the program was run by: disklabel_unixfs when
 * it is built into OpenBSD. */
static void print_usage(void) {
    const char *p = usage, *at;
    while ((at = strstr(p, "disklabel.filsys")) != NULL) {
        fprintf(stderr, "%.*s%s", (int)(at - p), p, prog);
        p = at + strlen("disklabel.filsys");
    }
    fputs(p, stderr);
}

static int bad(const char *what, const char *arg) {
    fprintf(stderr, "%s: bad %s '%s'\n", prog, what, arg);
    return -1;
}

/* A count of sectors: N, Nt (tracks) or Nc (cylinders).  "" is 0. */
static int parse_count(const char *s, const filsys_label_t *g, uint64_t *out) {
    if (!*s) {
        *out = 0;
        return 0;
    }
    char *end = NULL;
    if (*s < '0' || *s > '9')
        return -1;       /* strtoull would take a sign and wrap it */
    errno = 0;
    unsigned long long v = strtoull(s, &end, 10);
    if (end == s || errno)
        return -1;
    uint64_t unit = 1;
    if (*end == 't' || *end == 'c') {
        if (!g->sects || (*end == 'c' && !g->heads))
            return -1;   /* needs -g */
        unit = *end == 't' ? g->sects : (uint64_t)g->heads * g->sects;
        end++;
    }
    if (*end || v > UINT64_MAX / unit)
        return -1;
    *out = v * unit;
    return 0;
}

/* -g C/H/S: three positive numbers, heads * sectors in 32 bits and the
 * disk's bytes in a file offset. */
static int parse_geometry(const char *s, filsys_label_t *g) {
    uint64_t v[3];
    for (int i = 0; i < 3; i++) {
        char *end = NULL;
        if (*s < '0' || *s > '9')
            return -1;
        errno = 0;
        v[i] = strtoull(s, &end, 10);
        if (errno || !v[i] || v[i] > UINT32_MAX || *end != (i < 2 ? '/' : '\0'))
            return -1;
        s = end + 1;
    }
    if (v[1] * v[2] > UINT32_MAX || v[0] > (uint64_t)INT64_MAX / 512 / (v[1] * v[2]))
        return -1;
    g->cyls = (uint32_t)v[0];
    g->heads = (uint32_t)v[1];
    g->sects = (uint32_t)v[2];
    return 0;
}

static int parse_slice(const char *arg, filsys_label_t *t) {
    char buf[128];
    size_t len = strlen(arg);
    if (len >= sizeof buf)
        return bad("slice", arg);
    memcpy(buf, arg, len + 1);
    char *f[4] = { NULL, NULL, "", "" };
    int n = 0;
    for (char *p = buf; n < 4; n++) {
        f[n] = p;
        char *c = strchr(p, ':');
        if (!c) { n++; break; }
        *c = '\0';
        p = c + 1;
    }
    if (n < 2)
        return bad("slice (want slice:start[:size[:type]])", arg);
    char *end = NULL;
    long s = strtol(f[0], &end, 10);
    if (end == f[0] || *end || s < 0 || s >= FILSYS_NSLICE)
        return bad("slice number", arg);
    uint64_t start, size;
    if (!*f[1] || parse_count(f[1], t, &start))
        return bad("slice start (sectors, or Nt/Nc with -g)", arg);
    if (parse_count(f[2], t, &size))
        return bad("slice size (sectors, or Nt/Nc with -g)", arg);
    unsigned long type = 0;
    if (*f[3]) {
        type = strtoul(f[3], &end, 0);
        if (*end || type > 0xffff)
            return bad("slice type", arg);
    }
    if (t->mask & (1 << s))
        return bad("slice (named twice)", arg);
    t->mask |= 1 << s;
    t->start[s] = start;
    t->size[s] = size;
    t->type[s] = (uint16_t)type;
    return 0;
}

static int print_label_with(const char *path, const char *label, filsys_label_t *t) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        fprintf(stderr, "%s: %s: %s\n", prog, path, strerror(errno));
        return 1;
    }
    const char *why = NULL;
    int rc = filsys_label_read(fd, label, t, &why);
    close(fd);
    if (rc) {
        fprintf(stderr, "%s: %s: %s\n", prog, path, why ? why : "no disk label");
        return 1;
    }
    printf("%s: %s disk label%s", path, t->kind, t->floppy ? " (floppy)" : "");
    if (t->cyls || t->heads || t->sects)
        printf(", geometry %u/%u/%u", t->cyls, t->heads, t->sects);
    printf("\n");
    /* Where it lies, when that is not fixed by its kind. */
    if (t->base)
        printf("in the MBR partition from sector %llu, %llu sectors\n",
               (unsigned long long)t->base, (unsigned long long)t->basesize);
    if (!strcmp(t->kind, "bsd"))
        printf("at sector %llu byte %llu, %s-endian\n", (unsigned long long)(t->at / 512),
               (unsigned long long)(t->at % 512), t->big ? "big" : "little");
    if (!strcmp(t->kind, "3b2"))
        printf("logical sector 0 is sector %llu\n", (unsigned long long)(t->at / 512));
    if (t->bootlen)
        printf("loader: %u blocks from logical block %u\n", t->bootlen / 1024, t->bootat);
    if (!strcmp(t->kind, "next") && t->bootat)
        printf("boot code at sector %u\n", t->bootat);
    char act[16] = "none";
    if (t->active > 0)
        snprintf(act, sizeof act, "%d", t->active);
    if (t->active)
        printf("active: %s%s\n", t->active > 0 ? "MBR entry " : "", act);
    printf("slice       start        size  type\n");
    for (int i = 0; i < FILSYS_NSLICE; i++)
        if (t->mask & (1 << i))
            printf("%5d %11llu %11llu  %u\n", i, (unsigned long long)t->start[i],
                   (unsigned long long)t->size[i], t->type[i]);
    for (int i = 0; i < t->nremap; i++)
        printf("bad sector%s %llu%s replaced by %llu%s\n", t->remap[i].len > 1 ? "s" : "",
               (unsigned long long)t->remap[i].bad,
               t->remap[i].len > 1 ? "..." : "", (unsigned long long)t->remap[i].alt,
               t->remap[i].len > 1 ? "..." : "");
    /* The command that writes it again.  The UNIX PC's slice 0 is the
     * whole disk, implied; its slices have no type. */
    int unixpc = !strcmp(t->kind, "unixpc");
    if (filsys_label_iv_name(t)) {
        printf("  %s -d %s %s\n", prog, filsys_label_iv_name(t), path);
        return 0;
    }
    printf("  %s -t %s", prog, t->kind);
    if (t->active)
        printf(" -a %s", act);
    if (t->cyls && t->heads && t->sects)
        printf(" -g %u/%u/%u", t->cyls, t->heads, t->sects);
    for (int i = 0; i < FILSYS_NSLICE; i++) {
        if (!(t->mask & (1 << i)) || (unixpc && i == 0))
            continue;
        printf(" -s %d:%llu:%llu", i, (unsigned long long)t->start[i],
               (unsigned long long)t->size[i]);
        if (!unixpc)
            printf(":%u", t->type[i]);
    }
    printf(" %s\n", path);
    return 0;
}

static int print_label(const char *path, const char *label) {
    struct { filsys_label_t t; } *b = filsys_alloc(FILSYS_AL_SCRATCH, sizeof *b, 1);
    if (!b)
        return -ENOMEM;
    int rc = print_label_with(path, label, &b->t);
    filsys_free(FILSYS_AL_SCRATCH, b, sizeof *b);
    return rc;
}

/* -a alone: the active flags of the MBR on path, nothing else. */
static int set_active(const char *path, int active, const char *label) {
    int fd = open(path, O_RDWR);
    if (fd < 0) {
        fprintf(stderr, "%s: %s: %s\n", prog, path, strerror(errno));
        return 1;
    }
    const char *why = NULL;
    int rc = filsys_label_active(fd, active, &why);
    if (close(fd) < 0 && !rc) {
        why = strerror(errno);
        rc = -EIO;
    }
    if (rc) {
        fprintf(stderr, "%s: %s: %s\n", prog, path, why ? why : "cannot write");
        return 1;
    }
    return print_label(path, label);
}

/* The canonical name of an edition, or NULL. */
static const char *edition_name(int edition) {
    const filsys_format_t *f;
    for (size_t i = 0; (f = filsys_format_nth(i)) != NULL; i++)
        if (f->edition == edition)
            return f->name;
    return NULL;
}

/* -k: the slices of the label on path (or of *spec, nslices > 0) into the
 * OpenBSD disklabel the kernel keeps for it. */
static int set_incore_with(const char *path, const char *label, const filsys_label_t *spec,
                      int nslices, filsys_label_t *t) {
    int fd = open(path, O_RDWR);
    if (fd < 0) {
        fprintf(stderr, "%s: %s: %s\n", prog, path, strerror(errno));
        return 1;
    }
    uint64_t size = 0;
    const char *why = NULL;
    if (filsys_dev_size(fd, &size) < 0 || size < 512) {
        fprintf(stderr, "%s: %s: cannot tell its size\n", prog, path);
        close(fd);
        return 1;
    }
    if (nslices) {
        /* An empty size runs the slice to the next one or the disk's end. */
        *t = *spec;
        t->kind = "-s";
        for (int s = 0; s < FILSYS_NSLICE; s++) {
            if ((t->mask & (1 << s)) &&
                (t->start[s] >= size / 512 || t->size[s] > size / 512 - t->start[s])) {
                fprintf(stderr, "%s: %s: slice %d does not fit on the disk\n", prog,
                        path, s);
                close(fd);
                return 1;
            }
            if (!(t->mask & (1 << s)) || t->size[s])
                continue;
            uint64_t end = size / 512;
            for (int o = 0; o < FILSYS_NSLICE; o++)
                if ((t->mask & (1 << o)) && t->start[o] > t->start[s] && t->start[o] < end)
                    end = t->start[o];
            t->size[s] = end > t->start[s] ? end - t->start[s] : 0;
        }
    } else {
        int rc = filsys_label_read(fd, label, t, &why);
        if (rc) {
            fprintf(stderr, "%s: %s: %s%s\n", prog, path, why ? why : "no disk label",
                    rc == -ENOENT ? " (-s gives the slices of a disk without one)" : "");
            close(fd);
            return 1;
        }
        if (!strcmp(t->kind, "openbsd")) {
            fprintf(stderr, "%s: %s: its label is OpenBSD's own, which the "
                    "kernel reads itself\n", prog, path);
            close(fd);
            return 1;
        }
    }
    int ed[FILSYS_NSLICE];
    for (int s = 0; s < FILSYS_NSLICE; s++) {
        ed[s] = -1;
        if (!(t->mask & (1 << s)))
            continue;
        filsys_detect_t d;
        const char *w = NULL;
        int rc = nslices
            ? filsys_detect(&d, fd, t->start[s] * 512, size, FILSYS_UNIX, &w)
            : filsys_detect_slice(&d, fd, 0, size, s, t->kind, FILSYS_UNIX, &w);
        if (rc == 0 && !(nslices
                ? filsys_survey(&d, path, t->start[s] * 512, FILSYS_SLICE_NONE, NULL)
                : filsys_survey(&d, path, 0, s, t->kind)))
            ed[s] = d.edition;
        if (t->nremap && (t->remap_mask & (1 << s)))
            fprintf(stderr, "%s: warning: slice %d has bad sectors its "
                    "driver replaced, which the OpenBSD partition reads unreplaced; "
                    "mount.filsys -o slice=%d reads them replaced\n", prog, s, s);
    }
    char letter[FILSYS_NSLICE];
    int rc = filsys_label_incore(fd, t, ed, letter, &why);
    close(fd);
    if (rc) {
        fprintf(stderr, "%s: %s: %s\n", prog, path, why);
        return 1;
    }
    if (nslices)
        printf("%s: the slices given, in the kernel's OpenBSD disklabel (in memory only)\n", path);
    else
        printf("%s: the %s label's slices, in the kernel's OpenBSD disklabel (in memory only)\n",
               path, t->kind);
    printf("slice  partition       start        size  file system\n");
    for (int s = 0; s < FILSYS_NSLICE; s++) {
        if (!(t->mask & (1 << s)))
            continue;
        const char *n = edition_name(ed[s]);
        printf("%5d  %-9c %11llu %11llu  %s\n", s, letter[s],
               (unsigned long long)t->start[s], (unsigned long long)t->size[s],
               n ? n : "none found");
    }
    return 0;
}

static int set_incore(const char *path, const char *label, const filsys_label_t *spec,
                      int nslices) {
    struct { filsys_label_t t; } *b = filsys_alloc(FILSYS_AL_SCRATCH, sizeof *b, 1);
    if (!b)
        return -ENOMEM;
    int rc = set_incore_with(path, label, spec, nslices, &b->t);
    filsys_free(FILSYS_AL_SCRATCH, b, sizeof *b);
    return rc;
}

/* The boot code is any file, up to the largest a label holds (a UNIX PC
 * loader area of 65535 blocks).  Returns 0, or -1 with the reason said. */
static int read_boot(const char *path, stralloc *boot) {
    const size_t max = 65535u * (size_t)1024, step = 65536;
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        fprintf(stderr, "%s: %s: %s\n", prog, path, strerror(errno));
        return -1;
    }
    const char *why = NULL;
    for (;;) {
        if (!stralloc_readyplus(boot, step)) {
            why = strerror(errno);
            break;
        }
        ssize_t n = read(fd, boot->s + boot->len, step);
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0)
            why = "read error";
        if (n <= 0)
            break;
        boot->len += (size_t)n;
        if (boot->len > max) {
            why = "too big for any label";
            break;
        }
    }
    close(fd);
    if (!why && !boot->len)
        why = "empty";
    if (why) {
        fprintf(stderr, "%s: %s: %s\n", prog, path, why);
        return -1;
    }
    return 0;
}

static int run(int argc, char **argv, filsys_label_t *spec, stralloc *boot) {
    const char *slash = strrchr(argv[0], '/');
    prog = slash ? slash + 1 : argv[0];

    const char *kind = NULL, *label = NULL;
    memset(spec, 0, sizeof *spec);
    const char *slices[FILSYS_NSLICE * 2];
    int nslices = 0;
    int c;

    const char *desc = NULL, *bootfile = NULL;
    int incore = 0, active = 0;
    subgetopt l = SUBGETOPT_ZERO;
    char const *const *args = (char const *const *)argv;
    char const *operand[1] = {NULL};
    int noperand = 0;
    while ((c = filsys_getopt(argc, args, ":t:g:s:d:b:L:ka:",
                              &l, operand, 1, &noperand)) != -1) {
        switch (c) {
        case 'a':
            if (!strcmp(l.arg, "none")) {
                active = -1;
            } else if (l.arg[0] >= '1' && l.arg[0] <= '4' && !l.arg[1]) {
                active = l.arg[0] - '0';
            } else {
                bad("active partition (want 1 to 4, or none)", l.arg);
                return 1;
            }
            break;
        case 'k':
            incore = 1;
            break;
        case 'b':
            bootfile = l.arg;
            break;
        case 'd':
            desc = l.arg;
            break;
        case 't':
            kind = l.arg;
            break;
        case 'L':
            label = l.arg;
            break;
        case 'g':
            if (parse_geometry(l.arg, spec)) {
                bad("geometry (want cyls/heads/sectors)", l.arg);
                return 1;
            }
            break;
        case 's':
            if (nslices == (int)(sizeof slices / sizeof slices[0])) {
                bad("slice (too many)", l.arg);
                return 1;
            }
            slices[nslices++] = l.arg;   /* parsed after -g, whatever the order */
            break;
        default:
            filsys_badopt(prog, c, &l);
            print_usage();
            return 1;
        }
    }
    if (desc && !strcmp(desc, "list") && noperand == 0) {
        filsys_label_iv_list(stdout);
        return 0;
    }
    if (noperand != 1) {
        print_usage();
        return 1;
    }
    const char *path = operand[0];
    /* -k sets the kernel's label, an ioctl no promise of pledge(2) allows */
    filsys_sandbox(path, kind || desc || active || incore, bootfile, !incore);
    if (incore) {
        if (kind || desc || bootfile || active || (label && nslices)) {
            fprintf(stderr, "%s: -k takes the label found (or -L's), or -s slices; "
                    "no -a, -t, -d or -b\n", prog);
            return 1;
        }
        for (int i = 0; i < nslices; i++)
            if (parse_slice(slices[i], spec))
                return 1;
        return set_incore(path, label, spec, nslices);
    }
    if (desc) {
        const char *why = NULL;
        if ((kind && strcmp(kind, "unixpc")) || nslices || spec->cyls || active) {
            fprintf(stderr, "%s: -d gives the whole label: no -a, -g, -s or other -t\n", prog);
            return 1;
        }
        if (filsys_label_iv(desc, spec, &why)) {
            fprintf(stderr, "%s: %s: %s\n", prog, desc, why);
            return 1;
        }
        kind = "unixpc";
    }
    if (!kind) {
        if (nslices || spec->cyls || bootfile) {
            fprintf(stderr, "%s: -s, -g and -b need -t or -d to write a label\n", prog);
            return 1;
        }
        return active ? set_active(path, active, label) : print_label(path, label);
    }
    if (label) {
        fprintf(stderr, "%s: -L reads a label; -t names the kind written\n", prog);
        return 1;
    }
    for (int i = 0; i < nslices; i++)
        if (parse_slice(slices[i], spec))
            return 1;
    spec->active = active;
    if (bootfile) {
        if (read_boot(bootfile, boot))
            return 1;
        spec->boot = (const uint8_t *)boot->s;
        spec->bootlen = (uint32_t)boot->len;
    }

    /* A run that fails leaves no file it made, and no image it grew. */
    if (!filsys_label_kind_known(kind)) {
        bad("label kind", kind);
        return 1;
    }
    int created = 0;
    off_t grown_from = -1;
    int fd = open(path, O_RDWR);
    if (fd < 0 && errno == ENOENT) {
        fd = open(path, O_RDWR | O_CREAT | O_EXCL, 0666);
        created = fd >= 0;
    }
    if (fd < 0) {
        fprintf(stderr, "%s: %s: %s\n", prog, path, strerror(errno));
        return 1;
    }
    /* A new image is made the size of its geometry; an existing one is
     * grown to it only for the UNIX PC label, which must not be longer than
     * its disk.  Another kind leaves the image as long as it is (a simh disk
     * may be shorter than its geometry). */
    struct stat st;
    uint64_t want = (uint64_t)spec->cyls * spec->heads * spec->sects * 512;
    if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && (uint64_t)st.st_size < want &&
        (st.st_size == 0 || !strcmp(kind, "unixpc"))) {
        if (ftruncate(fd, (off_t)want) < 0) {
            fprintf(stderr, "%s: %s: %s\n", prog, path, strerror(errno));
            close(fd);
            if (created)
                unlink(path);
            return 1;
        }
        grown_from = st.st_size;
    }
    const char *why = NULL;
    int rc = filsys_label_write(fd, kind, spec, &why);
    if (rc && !created && grown_from >= 0 && ftruncate(fd, grown_from) < 0)
        fprintf(stderr, "%s: %s: left grown: %s\n", prog, path, strerror(errno));
    if (close(fd) < 0 && !rc) {
        why = strerror(errno);
        rc = -EIO;
    }
    if (rc) {
        if (created)
            unlink(path);
        fprintf(stderr, "%s: %s: %s\n", prog, path, why ? why : "cannot write");
        return 1;
    }
    return print_label(path, kind);   /* what was written, whatever else is found */
}

int main(int argc, char **argv) {
    struct { filsys_label_t spec; } *b = filsys_alloc(FILSYS_AL_SCRATCH, sizeof *b, 1);
    if (!b) {
        perror(argv[0]);
        return 1;
    }
    stralloc boot = STRALLOC_ZERO;
    int rc = run(argc, argv, &b->spec, &boot);
    stralloc_free(&boot);
    filsys_free(FILSYS_AL_SCRATCH, b, sizeof *b);
    return rc;
}
