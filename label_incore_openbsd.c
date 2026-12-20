/* Copyright (C) 2026 David Walther */
/* SPDX-License-Identifier: ISC */
/* label_incore_openbsd.c - disklabel.filsys -k on OpenBSD: the slices of a
 * foreign disk label as partitions of the OpenBSD disklabel the kernel keeps
 * for the disk in memory (DIOCSDINFO).  Nothing is written on the disk, whose
 * own label (and, on an old UNIX disk, the root file system that sector 1 of
 * an OpenBSD label would overwrite) stays as it is; the in-core label lasts
 * until the device is unconfigured (vnconfig -u) or its medium changes.
 * Built when configure finds OpenBSD's <sys/disklabel.h>; label_incore_none.c
 * otherwise. */
#include <config.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/types.h>
#include <sys/ioctl.h>
#include <sys/dkio.h>
#include <sys/disklabel.h>

#include "filsys.h"
#include "filsys_ops.h"

/* The partition type for an edition: OpenBSD's disklabel still has the old
 * UNIX types (sys/disklabel.h), and fsck(8) and mount(8) leave them alone. */
static uint8_t fstype_of(int edition) {
    switch (edition) {
    case FILSYS_V6:
        return FS_V6;
    case FILSYS_V7: case FILSYS_32V: case FILSYS_COHERENT: case FILSYS_XENIX:
        return FS_V7;
    case FILSYS_BSD41: case FILSYS_BSD29: case FILSYS_BSD211:
        return FS_V71K;
    case FILSYS_V8: case FILSYS_V9: case FILSYS_V10:
        return FS_V8;
    case FILSYS_SYSIII: case FILSYS_SVR2: case FILSYS_SVR4:
        return FS_SYSV;
    default:
        return FS_OTHER;
    }
}

/* The kernel's checksum (dkcksum in kern/subr_disk.c): the XOR of the label's
 * 16-bit words, partitions included, is 0. */
static uint16_t cksum(const struct disklabel *lp) {
    const uint16_t *p = (const uint16_t *)(const void *)lp;
    const uint16_t *end = (const uint16_t *)(const void *)&lp->d_partitions[lp->d_npartitions];
    uint16_t sum = 0;
    while (p < end)
        sum ^= *p++;
    return sum;
}

int filsys_label_incore(int fd, const filsys_label_t *t, const int *edition,
                        char letter[FILSYS_NSLICE], const char **why) {
    static char msg[160];
    struct disklabel lp;
    memset(letter, 0, FILSYS_NSLICE);
    if (ioctl(fd, DIOCGDINFO, &lp) < 0) {
        int e = errno;
        snprintf(msg, sizeof msg, "cannot read its OpenBSD disklabel: %s "
                 "(give the raw whole-disk device, /dev/rvnd0c)", strerror(e));
        *why = msg;
        return -e;
    }
    uint32_t ss = lp.d_secsize;
    if (ss < 512 || ss % 512) {
        snprintf(msg, sizeof msg, "a sector of %u bytes", ss);
        *why = msg;
        return -EINVAL;
    }
    uint32_t per = ss / 512;
    uint64_t dsize = DL_GETDSIZE(&lp);   /* in sectors of ss bytes */

    /* Slice N is partition N, as the BSD, VTOC, Sun and UNIX PC labels number
     * them (their slice 2, like OpenBSD's c, is mostly the whole disk); a
     * slice covering the whole disk is c itself; the others take the first
     * free letters. */
    int part[FILSYS_NSLICE];
    unsigned used = 1u << RAW_PART;
    for (int s = 0; s < FILSYS_NSLICE; s++) {
        part[s] = -1;
        if (!(t->mask & (1 << s)))
            continue;
        if (t->start[s] > dsize * per || t->size[s] > dsize * per - t->start[s]) {
            snprintf(msg, sizeof msg, "slice %d runs past the end of the disk", s);
            *why = msg;
            return -EINVAL;
        }
        if (t->start[s] % per || t->size[s] % per) {
            snprintf(msg, sizeof msg, "slice %d is not in whole %u-byte sectors", s, ss);
            *why = msg;
            return -EINVAL;
        }
        if (t->start[s] == 0 && t->size[s] / per == dsize)
            part[s] = RAW_PART;
        else if (s < MAXPARTITIONS && s != RAW_PART) {
            part[s] = s;
            used |= 1u << s;
        }
    }
    for (int s = 0; s < FILSYS_NSLICE; s++) {
        if (!(t->mask & (1 << s)) || part[s] != -1)
            continue;
        int p = 0;
        while (p < MAXPARTITIONS && (used & (1u << p)))
            p++;
        if (p == MAXPARTITIONS) {
            snprintf(msg, sizeof msg, "slice %d: no partition letter is left "
                     "(an OpenBSD disklabel has %d)", s, MAXPARTITIONS);
            *why = msg;
            return -E2BIG;
        }
        part[s] = p;
        used |= 1u << p;
    }

    /* The label the kernel has, with its partitions but c replaced. */
    int npart = RAW_PART + 1;
    for (int p = 0; p < MAXPARTITIONS; p++)
        if (p != RAW_PART)
            memset(&lp.d_partitions[p], 0, sizeof lp.d_partitions[p]);
    for (int s = 0; s < FILSYS_NSLICE; s++) {
        if (part[s] < 0 || part[s] == RAW_PART)
            continue;
        struct partition *pp = &lp.d_partitions[part[s]];
        DL_SETPOFFSET(pp, t->start[s] / per);
        DL_SETPSIZE(pp, t->size[s] / per);
        pp->p_fstype = fstype_of(edition[s]);
        if (part[s] + 1 > npart)
            npart = part[s] + 1;
    }
    for (int s = 0; s < FILSYS_NSLICE; s++)
        if (part[s] >= 0)
            letter[s] = (char)('a' + part[s]);
    /* The foreign slices lie anywhere on the disk: all of it is OpenBSD's to
     * describe, so disklabel(8) does not call them out of bounds. */
    DL_SETBSTART(&lp, 0);
    DL_SETBEND(&lp, dsize);
    lp.d_npartitions = (uint16_t)npart;
    lp.d_checksum = 0;
    lp.d_checksum = cksum(&lp);
    if (ioctl(fd, DIOCSDINFO, &lp) < 0) {
        int e = errno;
        snprintf(msg, sizeof msg, "the kernel refused the label: %s%s", strerror(e),
                 e == EBADF ? " (the device must be opened for writing)" : "");
        *why = msg;
        memset(letter, 0, FILSYS_NSLICE);
        return -e;
    }
    return 0;
}
