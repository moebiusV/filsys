/* filsys_sandbox.h - what the OpenBSD programs give up once their options say
 * which files they need (unveil(2), pledge(2)).  Elsewhere it does nothing.
 *
 * SPDX-License-Identifier: ISC */
#ifndef FILSYS_SANDBOX_H
#define FILSYS_SANDBOX_H

#include <stddef.h>
#ifdef __OpenBSD__
#include <err.h>
#include <unistd.h>
#endif

/* From here the program sees `image` (writing and making it too if `writes`)
 * and `extra`, a file it only reads (or NULL), and no other; with `restrict_calls`
 * it also keeps only the system calls that needs.  Stops the program if the
 * kernel refuses. */
static inline void filsys_sandbox(const char *image, int writes,
                                  const char *extra, int restrict_calls) {
#ifdef __OpenBSD__
    if (unveil(image, writes ? "rwc" : "r") != 0)
        err(1, "unveil %s", image);
    if (extra && unveil(extra, "r") != 0)
        err(1, "unveil %s", extra);
    if (unveil(NULL, NULL) != 0)
        err(1, "unveil");
    if (restrict_calls &&
        pledge(writes ? "stdio rpath wpath cpath flock disklabel"
                      : "stdio rpath flock disklabel", NULL) != 0)
        err(1, "pledge");
#else
    (void)image;
    (void)writes;
    (void)extra;
    (void)restrict_calls;
#endif
}

/* The same for a program that reads `image` and writes a tree into `dir`,
 * making it: no other file is seen.  `restrict_calls` must be 0 if it sets
 * owners or set-id bits, which pledge(2) strips. */
static inline void filsys_sandbox_tree(const char *image, const char *dir,
                                       int restrict_calls) {
#ifdef __OpenBSD__
    if (unveil(image, "r") != 0)
        err(1, "unveil %s", image);
    if (unveil(dir, "rwc") != 0)
        err(1, "unveil %s", dir);
    if (unveil(NULL, NULL) != 0)
        err(1, "unveil");
    if (restrict_calls &&
        pledge("stdio rpath wpath cpath fattr dpath flock disklabel", NULL) != 0)
        err(1, "pledge");
#else
    (void)image;
    (void)dir;
    (void)restrict_calls;
#endif
}

#endif
