/* label.c - disk labels: the slices of a labelled disk image.
 *
 * Most of the disks filsys reads have no label: their partition table is
 * compiled into the kernel, and offset= names where a filesystem starts.  Some
 * carry one in their first sectors.  Each kind this library knows is one entry
 * in `kinds`: a function that lists the slices the label names, and one that
 * stacks a slice's transport on the image (filsys_io_t), so that the
 * filesystem code reads bytes of the slice and never sees the disk.
 *
 * SPDX-License-Identifier: ISC
 */
#define _POSIX_C_SOURCE 200809L

#include "filsys.h"
#include "filsys_ops.h"
#include "unixpc.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>

static const struct label_kind {
    const char *name;
    int (*slices)(filsys_edition_t *fs, const char **why);
    int (*bind)(filsys_edition_t *fs, int slice, const char **why);
} kinds[] = {
    { "unixpc", unixpc_slices, unixpc_bind },   /* AT&T UNIX PC / 3B1 */
};
enum { NKINDS = sizeof kinds / sizeof kinds[0] };

/* The kind whose label is on the image, with its slice mask; -ENOENT if none. */
static int find_kind(filsys_edition_t *fs, const struct label_kind **out,
                     const char **why) {
    for (int k = 0; k < NKINDS; k++) {
        int mask = kinds[k].slices(fs, why);
        if (mask == -ENOENT)
            continue;
        *out = &kinds[k];
        return mask;
    }
    if (why)
        *why = "no disk label";
    return -ENOENT;
}

int filsys_label_slices(filsys_edition_t *fs, const char **kind, const char **why) {
    const struct label_kind *k = NULL;
    int mask = find_kind(fs, &k, why);
    if (kind)
        *kind = k ? k->name : NULL;
    return mask;
}

int filsys_label_bind(filsys_edition_t *fs, int slice, const char **why) {
    const struct label_kind *k = NULL;
    int mask = find_kind(fs, &k, why);
    if (mask < 0)
        return mask;
    if (slice < 0 || slice >= FILSYS_NSLICE || !(mask & (1 << slice))) {
        if (why)
            *why = "the disk label has no such slice";
        return -ENOENT;
    }
    return k->bind(fs, slice, why);
}

int filsys_detect_slice(filsys_detect_t *out, int fd, uint64_t offset,
                        uint64_t size, int slice, int filter, const char **why) {
    if (slice == FILSYS_SLICE_NONE)
        return filsys_detect(out, fd, offset, size, filter, why);
    filsys_edition_t ed;
    memset(&ed, 0, sizeof ed);
    ed.fd = fd;
    ed.io = &filsys_io_file;
    if (filsys_label_bind(&ed, slice, why))
        return -1;
    int rc = filsys_detect_io(out, &ed, fd, 0, ed.imgsize, filter, why);
    filsys_io_release(&ed);
    return rc;
}

int filsys_label_pick(int fd, int filter, int *slice, const char **why) {
    static char msg[160];
    filsys_edition_t ed;
    memset(&ed, 0, sizeof ed);
    ed.fd = fd;
    ed.io = &filsys_io_file;
    const char *kind = NULL;
    int mask = filsys_label_slices(&ed, &kind, why);

    if (*slice != FILSYS_SLICE_NONE) {
        if (mask == -ENOENT) {
            if (why)
                *why = "slice= given, but the image has no disk label";
            return -EINVAL;
        }
        if (mask < 0)
            return mask;
        if (*slice < 0 || *slice >= FILSYS_NSLICE || !(mask & (1 << *slice))) {
            if (why)
                *why = "the disk label has no such slice";
            return -ENOENT;
        }
        return 0;
    }
    if (mask == -ENOENT)
        return 0;            /* no label: the flat image */
    if (mask < 0)
        return mask;         /* a label, but damaged: say so, do not guess */

    int found = FILSYS_SLICE_NONE, n = 0;
    char list[4 * FILSYS_NSLICE] = "";
    size_t len = 0;
    for (int s = 0; s < FILSYS_NSLICE; s++) {
        if (!(mask & (1 << s)))
            continue;
        filsys_detect_t det;
        const char *w = NULL;
        if (filsys_detect_slice(&det, fd, 0, 0, s, filter, &w) != 0)
            continue;
        found = s;
        n++;
        len += (size_t)snprintf(list + len, sizeof list - len, " %d", s);
    }
    if (n == 1) {
        *slice = found;
        return 0;
    }
    if (n == 0)
        snprintf(msg, sizeof msg, "%s disk label, but no filesystem in any slice", kind);
    else
        snprintf(msg, sizeof msg, "%s disk label with filesystems in slices%s; "
                 "name one with slice=N", kind, list);
    if (why)
        *why = msg;
    return n == 0 ? -ENOENT : -EINVAL;
}
