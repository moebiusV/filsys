/* Copyright (C) 2026 David Walther */
/* SPDX-License-Identifier: ISC */
/* next-label.c - the judge of NeXT disk labels: NeXT's own driver code
 * (driverkit label_subr.c and disk_label.c, compiled in by next-label.sh)
 * writes a label into an image, as IODiskPartition's writeLabel does, or reads
 * and checks one.
 *
 *   next-label make IMAGE SECSIZE FRONT [-v 1|2|3] [-o BASE] [-p PHYS]
 *                   [-b BOOTFILE] [-x ENTRY:SECTOR]... BASE SIZE [BASE SIZE]...
 *   next-label read IMAGE SECSIZE [-o BASE] [-p PHYS]
 *
 * -o: the sector (of 512 bytes) of the MBR partition the copies are in.
 * -p: the drive's block, which the copies are rounded to (SECSIZE if not
 * given).  -x: an entry of a version 1 or 2 label's bad-block table.  -b:
 * boot code, to the places disk(8) uses, checked by its rules (disk.c).
 */
#include "apple.h"

enum { ALT_GROUPS = 4, ALT_PER_GROUP = 16, GROUP_SIZE = 256, GROUP_OFF = 64 };

static void die(const char *what) {
    fprintf(stderr, "next-label: %s\n", what);
    exit(1);
}

static long number(const char *s) {
    char *end;
    long v = strtol(s, &end, 0);
    if (*s == '\0' || *end || v < 0)
        die("not a number");
    return v;
}

static void set(char *to, size_t n, const char *from) {
    int len = snprintf(to, n, "%s", from);
    if (len < 0 || (size_t)len >= n)
        die("a name too long");
}

struct drive { long secsize, phys, base, blocks, bytes; };

static void put_boot(FILE *f, const disk_label_t *l, const struct drive *d, const char *file) {
    FILE *b = fopen(file, "rb");
    if (!b)
        die("cannot open the boot code");
    char *buf = calloc(1, 65536);
    if (!buf)
        die("no memory");
    long size = (long)fread(buf, 1, 65536, b), dosbase = d->base * 512 / l->dl_secsize;
    if (ferror(b) || size == 0 || getc(b) != EOF)
        die("boot code unreadable, empty or too big for the judge");
    fclose(b);
    long lblblk = NLABELS * howmany(SIZEOF_DISK_LABEL_T, l->dl_secsize) + dosbase;
    long nblk = howmany(size, l->dl_secsize);
    for (int i = 0; i < NBOOTS; i++) {
        long at = l->dl_boot0_blkno[i];
        if (at < 0)
            continue;
        if (at < lblblk)
            die("boot block overlays labels");
        if (at + nblk > l->dl_front + dosbase)
            die("boot block extends beyond front porch");
        if (i < NBOOTS - 1 && at != l->dl_boot0_blkno[i + 1] && l->dl_boot0_blkno[i + 1] > 0 &&
            at + nblk > l->dl_boot0_blkno[i + 1])
            die("boot blocks overlay each other");
        if (fseek(f, at * l->dl_secsize, SEEK_SET) ||
            fwrite(buf, 1, (size_t)(nblk * l->dl_secsize), f) != (size_t)(nblk * l->dl_secsize))
            die("write");
    }
    free(buf);
}

static void make(int argc, char **argv, disk_label_t *l, struct drive *d, char *raw, int first,
                 int version, const char *boot, char **bad, int nbad) {
    if (first >= argc || argc - first > 2 * NPART || (argc - first) % 2)
        die("BASE SIZE pairs");
    FILE *f = fopen(argv[2], "r+b");
    if (!f)
        die("cannot open the image");
    l->dl_version = version == 1 ? DL_V1 : version == 2 ? DL_V2 : DL_V3;
    set(l->dl_label, sizeof l->dl_label, "judge");
    set(l->dl_name, sizeof l->dl_name, "Judge Disk");
    set(l->dl_type, sizeof l->dl_type, "fixed_rw_scsi");
    l->dl_secsize = (int)d->secsize;
    l->dl_ntrack = 16;
    l->dl_nsect = 32;
    l->dl_ncyl = 1000;
    l->dl_rpm = 3600;
    l->dl_front = (short)number(argv[4]);
    long dosbase = d->base * 512 / d->secsize;
    l->dl_boot0_blkno[0] = (int)(32 * 1024 / d->secsize + dosbase);
    l->dl_boot0_blkno[1] = (int)(96 * 1024 / d->secsize + dosbase);
    set(l->dl_hostname, sizeof l->dl_hostname, "next");
    l->dl_rootpartition = 'a';
    l->dl_rwpartition = 'b';
    for (int i = 0; i < NPART; i++)
        l->dl_part[i].p_base = l->dl_part[i].p_size = -1;
    for (int i = 0; first + 2 * i < argc; i++) {
        struct partition *p = &l->dl_part[i];
        p->p_base = (int)number(argv[first + 2 * i]);
        p->p_size = (int)number(argv[first + 1 + 2 * i]);
        p->p_bsize = 8192;
        p->p_fsize = 1024;
        p->p_opt = 't';
        p->p_cpg = 16;
        p->p_density = 4096;
        p->p_minfree = 10;
        p->p_newfs = 1;
        set(p->p_type, sizeof p->p_type, "4.4BSD");
    }
    int size = SIZEOF_DISK_LABEL_T - SIZEOF_DL_UN_T;
    char *ck = raw + DISK_LABEL_DL_UN;
    if (version != 3) {
        l->dl_ngroups = ALT_GROUPS;
        l->dl_ag_size = GROUP_SIZE;
        l->dl_ag_alts = ALT_PER_GROUP;
        l->dl_ag_off = GROUP_OFF;
        for (int i = 0; i < nbad; i++) {
            char *colon = strchr(bad[i], ':');
            if (!colon)
                die("-x ENTRY:SECTOR");
            *colon = '\0';
            long entry = number(bad[i]);
            if (entry >= NBAD - 1)
                die("entry past the table");
            l->dl_bad[entry] = (int)number(colon + 1);
        }
        int last = 0;
        for (int i = 0; i < NBAD; i++)
            if (l->dl_bad[i])
                last = i + 1;
        l->dl_bad[last] = -1;
        size = SIZEOF_DISK_LABEL_T;
        ck = raw + DISK_LABEL_DL_CHECKSUM;
    } else if (nbad) {
        die("a dlV3 label keeps no bad-block table");
    }
    put_disk_label(l, raw);
    /* NeXT's i386 put_disk_label writes dl_v3_checksum, the union's first two
     * bytes, after the table: on a little-endian host that spoils entry 0.
     * An m68k NeXT writes it whole, so put it again. */
    if (version != 3)
        put_word((unsigned)l->dl_bad[0], raw + DISK_LABEL_DL_UN);
    put_short(0, ck);
    put_short(checksum16((unsigned short *)raw, size >> 1), ck);
    if (check_label(raw, 0))
        die("the driver refuses the label it made");
    for (long i = 0; i < NLABELS; i++) {
        put_word((unsigned)(d->base * 512 / d->phys + i * d->blocks),
                 raw + DISK_LABEL_DL_LABEL_BLKNO);
        if (fseek(f, d->base * 512 + i * d->bytes, SEEK_SET) ||
            fwrite(raw, 1, (size_t)d->bytes, f) != (size_t)d->bytes)
            die("write");
    }
    if (boot)
        put_boot(f, l, d, boot);
    if (fclose(f))
        die("write");
}

static int show(const char *image, disk_label_t *l, const struct drive *d, char *raw) {
    FILE *f = fopen(image, "rb");
    if (!f)
        die("cannot open the image");
    int good = 0;
    for (long i = 0; i < NLABELS; i++) {
        long at = d->base * 512 / d->phys + i * d->blocks;
        if (fseek(f, d->base * 512 + i * d->bytes, SEEK_SET) ||
            fread(raw, 1, (size_t)d->bytes, f) != (size_t)d->bytes)
            break;
        const char *why = check_label(raw, (int)at);
        printf("label %ld at block %ld: %s\n", i, at, why ? why : "good");
        if (why || good++)
            continue;
        get_disk_label(raw, l);
        printf("name '%.24s' label '%.24s' secsize %d front %d geometry %d/%d/%d\n", l->dl_name,
               l->dl_label, l->dl_secsize, l->dl_front, l->dl_ncyl, l->dl_ntrack, l->dl_nsect);
        printf("boot blocks %d %d\n", l->dl_boot0_blkno[0], l->dl_boot0_blkno[1]);
        for (int k = 0; k < NPART; k++)
            if (l->dl_part[k].p_base >= 0 && l->dl_part[k].p_size > 0)
                printf("partition %c base %d size %d bsize %d fsize %d type %.8s\n", 'a' + k,
                       l->dl_part[k].p_base, l->dl_part[k].p_size, l->dl_part[k].p_bsize,
                       l->dl_part[k].p_fsize, l->dl_part[k].p_type);
        for (int k = 0; l->dl_version != DL_V3 && k < NBAD && l->dl_bad[k] != -1; k++)
            if (l->dl_bad[k])
                printf("bad entry %d sector %d\n", k, l->dl_bad[k]);
    }
    fclose(f);
    return good ? 0 : 1;
}

int main(int argc, char **argv) {
    if (argc < 4)
        die("usage: make IMAGE SECSIZE FRONT [options] BASE SIZE... | read IMAGE SECSIZE [options]");
    int making = !strcmp(argv[1], "make"), a = making ? 5 : 4, version = 3, nbad = 0;
    struct drive d = { number(argv[3]), 0, 0, 0, 0 };
    const char *boot = NULL;
    char **bad = calloc((size_t)argc, sizeof *bad);
    if (!bad)
        die("no memory");
    for (; a + 1 < argc && argv[a][0] == '-'; a += 2) {
        if (!strcmp(argv[a], "-v"))
            version = (int)number(argv[a + 1]);
        else if (!strcmp(argv[a], "-o"))
            d.base = number(argv[a + 1]);
        else if (!strcmp(argv[a], "-p"))
            d.phys = number(argv[a + 1]);
        else if (!strcmp(argv[a], "-b"))
            boot = argv[a + 1];
        else if (!strcmp(argv[a], "-x"))
            bad[nbad++] = argv[a + 1];
        else
            die("unknown option");
    }
    if (!d.phys)
        d.phys = d.secsize;
    if (d.secsize < 512 || d.secsize > 8192 || d.phys < 512 || d.phys > 8192)
        die("sector size");
    d.blocks = howmany(SIZEOF_DISK_LABEL_T, d.phys);
    d.bytes = d.blocks * d.phys;
    char *raw = calloc(1, (size_t)d.bytes);
    disk_label_t *l = calloc(1, sizeof *l);
    if (!raw || !l)
        die("no memory");
    int rc = 0;
    if (making) {
        if (argc < 6)
            die("make IMAGE SECSIZE FRONT BASE SIZE...");
        make(argc, argv, l, &d, raw, a, version, boot, bad, nbad);
    } else {
        rc = show(argv[2], l, &d, raw);
    }
    free(l);
    free(raw);
    free(bad);
    return rc;
}
