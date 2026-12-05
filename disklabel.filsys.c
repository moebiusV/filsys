/* Copyright (C) 2026 David Walther */
/* SPDX-License-Identifier: ISC */
/* disklabel.filsys.c - print or write the disk label of a disk image.
 *
 * Usage:
 *     disklabel.filsys [-L kind] image
 *     disklabel.filsys -t kind [-g cyls/heads/sectors] -s slice:start[:size[:type]]... image
 *     disklabel.filsys -d description image
 *     (-b bootfile with either: the boot code, where the kind keeps it)
 *
 * With no -t it prints the label the library finds (the kinds of label.c),
 * or with -L the label of that kind, overriding autodetection,
 * and the command that would write it again.  With -t it writes a label of
 * that kind (unixpc, smi, bsd211, vtoc, solaris, freebsd, dragonfly, openbsd,
 * netbsd, bsd, mbr).  start and size are 512-byte
 * sectors, or tracks with a `t` suffix, or cylinders with `c` (both need
 * -g).  An empty size runs the slice to the next one or to the end of the
 * disk.  A missing image is created at the size of its geometry; for the
 * UNIX PC label, one smaller than its geometry is grown.  The label is the whole job: mkfs.filsys
 * -S then makes a filesystem in a slice.  -d writes the UNIX PC label its
 * iv(1M) would from one of its disk descriptions (unixpc_iv.h); -d list
 * names them.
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

#include "filsys.h"
#include "unixpc.h"
#include "filsys_ops.h"

static const char usage[] =
    "usage: disklabel.filsys [-L kind] image\n"
    "       disklabel.filsys -t kind [-g cyls/heads/sectors]\n"
    "                        -s slice:start[:size[:type]] ... image\n"
    "       disklabel.filsys -d iv-description image   (-d list: the descriptions)\n"
    "  -b bootfile with -t or -d: boot code, where the kind of label keeps it\n"
    "  start and size are sectors of the disk, or tracks (12t) or cylinders (3c)\n"
    "  -L kind: read the label as this kind, not the kind found\n"
    "  kinds: unixpc smi bsd211 vtoc solaris freebsd dragonfly openbsd netbsd bsd mbr\n";

static int bad(const char *what, const char *arg) {
    fprintf(stderr, "disklabel.filsys: bad %s '%s'\n", what, arg);
    return -1;
}

/* A count of sectors: N, Nt (tracks) or Nc (cylinders).  "" is 0. */
static int parse_count(const char *s, const filsys_label_t *g, uint64_t *out) {
    if (!*s) {
        *out = 0;
        return 0;
    }
    char *end = NULL;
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
    if (*end)
        return -1;
    *out = v * unit;
    return 0;
}

static int parse_slice(const char *arg, filsys_label_t *t) {
    char buf[128];
    if (strlen(arg) >= sizeof buf)
        return bad("slice", arg);
    strcpy(buf, arg);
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

static int print_label(const char *path, const char *label) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        fprintf(stderr, "disklabel.filsys: %s: %s\n", path, strerror(errno));
        return 1;
    }
    filsys_label_t t;
    const char *why = NULL;
    int rc = filsys_label_read(fd, label, &t, &why);
    close(fd);
    if (rc) {
        fprintf(stderr, "disklabel.filsys: %s: %s\n", path, why ? why : "no disk label");
        return 1;
    }
    printf("%s: %s disk label%s", path, t.kind, t.floppy ? " (floppy)" : "");
    if (t.cyls || t.heads || t.sects)
        printf(", geometry %u/%u/%u", t.cyls, t.heads, t.sects);
    printf("\n");
    /* Where it lies, when that is not fixed by its kind. */
    if (t.base)
        printf("in the MBR partition from sector %llu, %llu sectors\n",
               (unsigned long long)t.base, (unsigned long long)t.basesize);
    if (!strcmp(t.kind, "bsd"))
        printf("at sector %llu byte %llu, %s-endian\n", (unsigned long long)(t.at / 512),
               (unsigned long long)(t.at % 512), t.big ? "big" : "little");
    if (t.bootlen)
        printf("loader: %u blocks from logical block %u\n", t.bootlen / 1024, t.bootat);
    printf("slice       start        size  type\n");
    for (int i = 0; i < FILSYS_NSLICE; i++)
        if (t.mask & (1 << i))
            printf("%5d %11llu %11llu  %u\n", i, (unsigned long long)t.start[i],
                   (unsigned long long)t.size[i], t.type[i]);
    for (int i = 0; i < t.nremap; i++)
        printf("bad sector%s %llu%s replaced by %llu%s\n", t.remap[i].len > 1 ? "s" : "",
               (unsigned long long)t.remap[i].bad,
               t.remap[i].len > 1 ? "..." : "", (unsigned long long)t.remap[i].alt,
               t.remap[i].len > 1 ? "..." : "");
    /* The command that writes it again.  The UNIX PC's slice 0 is the
     * whole disk, implied; its slices have no type. */
    int unixpc = !strcmp(t.kind, "unixpc");
    if (filsys_label_iv_name(&t)) {
        printf("  disklabel.filsys -d %s %s\n", filsys_label_iv_name(&t), path);
        return 0;
    }
    printf("  disklabel.filsys -t %s", t.kind);
    if (t.cyls && t.heads && t.sects)
        printf(" -g %u/%u/%u", t.cyls, t.heads, t.sects);
    for (int i = 0; i < FILSYS_NSLICE; i++) {
        if (!(t.mask & (1 << i)) || (unixpc && i == 0))
            continue;
        printf(" -s %d:%llu:%llu", i, (unsigned long long)t.start[i],
               (unsigned long long)t.size[i]);
        if (!unixpc)
            printf(":%u", t.type[i]);
    }
    printf(" %s\n", path);
    return 0;
}

int main(int argc, char **argv) {
    const char *kind = NULL, *label = NULL;
    filsys_label_t spec;
    memset(&spec, 0, sizeof spec);
    const char *slices[FILSYS_NSLICE * 2];
    int nslices = 0;
    int c;

    const char *desc = NULL, *bootfile = NULL;
    while ((c = getopt(argc, argv, "t:g:s:d:b:L:")) != -1) {
        switch (c) {
        case 'b':
            bootfile = optarg;
            break;
        case 'd':
            desc = optarg;
            break;
        case 't':
            kind = optarg;
            break;
        case 'L':
            label = optarg;
            break;
        case 'g': {
            unsigned cy, hd, se;
            char extra;
            if (sscanf(optarg, "%u/%u/%u%c", &cy, &hd, &se, &extra) != 3 ||
                !cy || !hd || !se) {
                bad("geometry (want cyls/heads/sectors)", optarg);
                return 1;
            }
            spec.cyls = cy;
            spec.heads = hd;
            spec.sects = se;
            break;
        }
        case 's':
            if (nslices == (int)(sizeof slices / sizeof slices[0])) {
                bad("slice (too many)", optarg);
                return 1;
            }
            slices[nslices++] = optarg;   /* parsed after -g, whatever the order */
            break;
        default:
            fputs(usage, stderr);
            return 1;
        }
    }
    if (desc && !strcmp(desc, "list") && optind == argc) {
        filsys_label_iv_list(stdout);
        return 0;
    }
    if (optind + 1 != argc) {
        fputs(usage, stderr);
        return 1;
    }
    const char *path = argv[optind];
    if (desc) {
        const char *why = NULL;
        if ((kind && strcmp(kind, "unixpc")) || nslices || spec.cyls) {
            fprintf(stderr, "disklabel.filsys: -d gives the whole label: no -g, -s or other -t\n");
            return 1;
        }
        if (filsys_label_iv(desc, &spec, &why)) {
            fprintf(stderr, "disklabel.filsys: %s: %s\n", desc, why);
            return 1;
        }
        kind = "unixpc";
    }
    if (!kind) {
        if (nslices || spec.cyls || bootfile) {
            fprintf(stderr, "disklabel.filsys: -s, -g and -b need -t or -d to write a label\n");
            return 1;
        }
        return print_label(path, label);
    }
    if (label) {
        fprintf(stderr, "disklabel.filsys: -L reads a label; -t names the kind written\n");
        return 1;
    }
    for (int i = 0; i < nslices; i++)
        if (parse_slice(slices[i], &spec))
            return 1;
    /* The boot code: any file, up to the largest a label holds (a UNIX PC
     * loader area of 65535 blocks). */
    static uint8_t boot[65535u * 1024];
    if (bootfile) {
        FILE *bf = fopen(bootfile, "rb");
        if (!bf) {
            fprintf(stderr, "disklabel.filsys: %s: %s\n", bootfile, strerror(errno));
            return 1;
        }
        size_t n = fread(boot, 1, sizeof boot, bf);
        int more = getc(bf) != EOF, err = ferror(bf);
        fclose(bf);
        if (err || more || n == 0) {
            fprintf(stderr, "disklabel.filsys: %s: %s\n", bootfile,
                    err ? "read error" : n ? "too big for any label" : "empty");
            return 1;
        }
        spec.boot = boot;
        spec.bootlen = (uint32_t)n;
    }

    int fd = open(path, O_RDWR | O_CREAT, 0666);
    if (fd < 0) {
        fprintf(stderr, "disklabel.filsys: %s: %s\n", path, strerror(errno));
        return 1;
    }
    /* A new image is made the size of its geometry; an existing one is
     * grown to it only for the UNIX PC label, which must not be longer than
     * its disk.  Another kind leaves the image as long as it is (a simh disk
     * may be shorter than its geometry). */
    struct stat st;
    uint64_t want = (uint64_t)spec.cyls * spec.heads * spec.sects * 512;
    if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && (uint64_t)st.st_size < want &&
        (st.st_size == 0 || !strcmp(kind, "unixpc")) &&
        ftruncate(fd, (off_t)want) < 0) {
        fprintf(stderr, "disklabel.filsys: %s: %s\n", path, strerror(errno));
        close(fd);
        return 1;
    }
    const char *why = NULL;
    int rc = filsys_label_write(fd, kind, &spec, &why);
    if (close(fd) < 0 && !rc) {
        why = strerror(errno);
        rc = -EIO;
    }
    if (rc) {
        fprintf(stderr, "disklabel.filsys: %s: %s\n", path, why ? why : "cannot write");
        return 1;
    }
    return print_label(path, kind);   /* what was written, whatever else is found */
}
