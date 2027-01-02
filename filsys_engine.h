/* filsys_engine.h - what the engine shows its frontends in the tree and not
 * to a user of the library: the allocation and clock seams, the message
 * buffers, and the probing of a transport.  Not installed; the public types
 * are in filsys.h, which this includes.  filsys_sys.h comes first, so that a
 * kernel build takes the system's types from its own headers.
 *
 * SPDX-License-Identifier: ISC
 */
#ifndef FILSYS_ENGINE_H
#define FILSYS_ENGINE_H

#include "filsys_sys.h"
#include "filsys.h"

struct filsys_io;
/* Every reading some probe accepts, up to `max`; returns how many. */
int filsys_detect_all_via(filsys_detect_t *c, int max, const struct filsys_io *io,
                          int fd, void *io_state, uint64_t imgsize,
                          uint64_t offset, uint64_t size);

/* ---- allocation seam ------------------------------------------------------
 *
 * The engine calls filsys_alloc/filsys_free directly; which arm supplies them
 * is a build/link choice, not a runtime vtable (the userspace arm is
 * malloc/calloc/free).  kind lets a kernel arm route the fixed-size hot kinds
 * to pool(9) and the rest to km_alloc(..., kd_nowait) without the engine
 * learning pools exist.  filsys_free carries the size because km_free(9)
 * requires it. */
typedef enum {
    FILSYS_AL_MOUNT,    /* filsys_edition_t + its right-sized caches */
    FILSYS_AL_BLOCK,    /* one logical block */
    FILSYS_AL_BLKLIST,  /* blocktree's growable block vector */
    FILSYS_AL_SCRATCH,  /* short-lived, variable */
} filsys_alloc_kind_t;

void *filsys_alloc(filsys_alloc_kind_t kind, size_t n, int zero);
void  filsys_free(filsys_alloc_kind_t kind, void *p, size_t n);

/* ---- the clock ------------------------------------------------------------
 * The time the engine stamps on inodes and superblocks, in seconds since
 * 1970.  Supplied, like the allocator, by the build: time(3) in userspace
 * (filsys_alloc_user.c), the kernel's clock in a kernel. */
int64_t filsys_now(void);

/* The same clock with the nanoseconds past the second, for the formats that
 * keep them. */
int64_t filsys_clock(uint32_t *nsec);

/* A time as an unsigned 32-bit field holds it: the nearest end of its range
 * for one it cannot, never the low bits of the number. */
static inline uint32_t filsys_time32(int64_t t) {
    return t < 0 ? 0 : t > 0xffffffffll ? 0xffffffffu : (uint32_t)t;
}
/* A random number for an inode's first generation, or 0 where the host has
 * none to give; supplied beside the clock. */
uint32_t filsys_random(void);

/* Text handed back by pointer (a reason, a list of names): a buffer of
 * FILSYS_TEXT_LEN bytes for each use.  Userspace gives each thread its own,
 * so that one thread's message is not another's; a kernel has one, and its
 * driver lets one mount at a time form and print a message. */
typedef enum {
    FILSYS_TEXT_TIE, FILSYS_TEXT_GEOM, FILSYS_TEXT_SNIFF, FILSYS_TEXT_ARCH,
    FILSYS_TEXT_USAGE, FILSYS_TEXT_MISMATCH, FILSYS_TEXT_NEAR,
    FILSYS_TEXT_ALIKE, FILSYS_TEXT_MAKE, FILSYS_TEXT_COUNT
} filsys_text_t;
enum { FILSYS_TEXT_LEN = 512 };
char *filsys_text(filsys_text_t which);

#endif /* FILSYS_ENGINE_H */
