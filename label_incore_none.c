/* Copyright (C) 2026 David Walther */
/* SPDX-License-Identifier: ISC */
/* label_incore_none.c - disklabel.filsys -k where the kernel keeps no
 * OpenBSD disklabel: it is refused.  label_incore_openbsd.c is the real one. */
#include <config.h>
#include <errno.h>
#include <string.h>

#include "filsys.h"
#include "filsys_ops.h"

int filsys_label_incore(int fd, const filsys_label_t *t, const int *edition,
                        char letter[FILSYS_NSLICE], const char **why) {
    (void)fd;
    (void)t;
    (void)edition;
    memset(letter, 0, FILSYS_NSLICE);
    *why = "-k sets OpenBSD's in-core disklabel, and this is not OpenBSD";
    return -ENOTSUP;
}
