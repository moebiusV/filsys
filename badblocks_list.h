/* badblocks_list.h - the bad-block list mkfs.filsys -l reads (see mkfs.filsys(1)).
 * Its parser, badblocks_list.c, is generated from grammars/badblocks.hbnf.
 *
 * SPDX-License-Identifier: ISC
 */
#ifndef BADBLOCKS_LIST_H
#define BADBLOCKS_LIST_H

#include <stddef.h>
#include <stdint.h>

#include "filsys_engine.h"

struct badblocks_list {
    filsys_bno_t *block;     /* the numbers, in the order of the file */
    size_t    n, cap;
};

/* Read the list at path ("-" is not special).  0, or -1 after the errors
 * have been printed as "file:line: message". */
int badblocks_list_parse(const char *path, struct badblocks_list *l);
void badblocks_list_free(struct badblocks_list *l);

#endif /* BADBLOCKS_LIST_H */
