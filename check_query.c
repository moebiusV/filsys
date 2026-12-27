/* check_query.c - what the checker (check.c, engine code) asks of its host:
 * the repair prompt, and an error's name.  A kernel driver has its own.
 *
 * SPDX-License-Identifier: ISC
 */
#include <config.h>
#include "filsys.h"
#include "filsys_ops.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

const char *filsys_host_strerror(int err) {
    return strerror(err);
}

/* The repair prompt; filsys_ops.h says what mode means.  Here, not inline in
 * the header, so that the engine files including filsys_ops.h need no stdio. */
static int query_said(int mode, const char *msg);

int filsys_query(int mode, const char *fmt, ...) {
    if (mode & FILSYS_CK_SILENT)
        return 0;
    enum { MSG = 256 };
    char *msg = filsys_alloc(FILSYS_AL_SCRATCH, MSG, 1);
    if (!msg)
        return 0;               /* nothing is mended unasked */
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, MSG, fmt, ap);
    va_end(ap);
    int yes = query_said(mode, msg);
    filsys_free(FILSYS_AL_SCRATCH, msg, MSG);
    return yes;
}

static int query_said(int mode, const char *msg) {
    if (mode & (FILSYS_CK_YES | FILSYS_CK_PREEN)) {
        printf("%s [yes]\n", msg);
        return 1;
    }
    if (!(mode & FILSYS_CK_ASK)) {
        printf("%s [no]\n", msg);
        return 0;
    }
    for (;;) {
        printf("%s [yes/no]? ", msg);
        fflush(stdout);
        int c = getchar();
        if (c == EOF)
            return 0;               /* end of input: decline, don't spin */
        if (c == '\n')
            continue;               /* empty line: ask again */
        while (getchar() != '\n' && !feof(stdin))
            ;                       /* drain the rest of the line */
        if (c == 'y' || c == 'Y') return 1;
        if (c == 'n' || c == 'N') return 0;
    }
}
