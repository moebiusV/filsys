/* filsys_getopt.h - the tools' options, read with skalibs's subgetopt.
 *
 * SPDX-License-Identifier: ISC */
#ifndef FILSYS_GETOPT_H
#define FILSYS_GETOPT_H

#include <skalibs/sgetopt.h>

/* The next option of argv, as subgetopt_r gives it, or -1 when all of it has
 * been read.  Operands met on the way, before, between or after the options,
 * go to operand[] (the first max of them) and *n counts every one; "--" ends
 * the options. */
int filsys_getopt(int argc, char const *const *argv, char const *opts,
                  subgetopt *l, char const **operand, int max, int *n);

/* Say what is wrong with the option for which filsys_getopt gave c, '?' or
 * ':' (opts begins with ':'). */
void filsys_badopt(const char *prog, int c, const subgetopt *l);

#endif
