/* filsys_alloc_user.c - the userspace allocation arm (malloc/calloc/free),
 * and the userspace clock (filsys_now).
 *
 * The engine calls filsys_alloc/filsys_free and filsys_now directly; this
 * file is the production userspace supplier.  A kernel build supplies its own arm, and a
 * fault-injection build supplies an arm that can fail allocations on demand.
 * kind is ignored here: every kind is a malloc.
 *
 * SPDX-License-Identifier: ISC
 */
#ifdef HAVE_CONFIG_H
#include "config.h"
#endif
#include "filsys_engine.h"

#include <stdlib.h>
#include <time.h>

void *filsys_alloc(filsys_alloc_kind_t kind, size_t n, int zero)
{
    (void)kind;
    return zero ? calloc(1, n) : malloc(n);
}

void filsys_free(filsys_alloc_kind_t kind, void *p, size_t n)
{
    (void)kind;
    (void)n;
    free(p);
}

int64_t filsys_now(void)
{
    return (int64_t)time(NULL);
}

uint32_t filsys_random(void)
{
    /* the OpenBSD tools are built without a configure */
#if defined(HAVE_ARC4RANDOM) || defined(__OpenBSD__)
    return arc4random();
#else
    return 0;
#endif
}
