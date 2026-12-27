/* filsys_getopt.c - the tools' options, read with skalibs's subgetopt.
 *
 * SPDX-License-Identifier: ISC */
#include <stdio.h>
#include <string.h>

#include "filsys_getopt.h"

int filsys_getopt(int argc, char const *const *argv, char const *opts,
                  subgetopt *l, char const **operand, int max, int *n)
{
    for (;;) {
        int c = subgetopt_r(argc, argv, opts, l);
        if (c != -1)
            return c;
        /* after "--" there are only operands */
        int rest = l->ind > 1 && l->ind <= argc && !strcmp(argv[l->ind - 1], "--");
        if (l->ind >= argc)
            return -1;
        do {
            if (*n < max)
                operand[*n] = argv[l->ind];
            ++*n;
            l->ind++;
        } while (rest && l->ind < argc);
        if (l->ind >= argc)
            return -1;
    }
}

void filsys_badopt(const char *prog, int c, const subgetopt *l)
{
    fprintf(stderr, c == ':' ? "%s: option requires an argument -- '%c'\n"
                             : "%s: invalid option -- '%c'\n", prog, l->problem);
}
