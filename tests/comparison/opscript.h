/* opscript.h - the operation scripts of the comparison drivers (opscript(5)).
 *
 * opscript.c, which defines these, is generated from grammars/opscript.hbnf by hbnf and links
 * with hbnf_conf.c (the top of the filsys tree).  A script is read whole before any operation
 * runs, so a malformed one is refused before it touches an image.
 *
 * SPDX-License-Identifier: ISC */
#ifndef OPSCRIPT_H
#define OPSCRIPT_H

/* What an operation does (opscript_kind). */
enum {
    OPS_CREATE, OPS_OCREAT, OPS_WRITE, OPS_VERIFY, OPS_TRUNC, OPS_UNLINK, OPS_MKDIR,
    OPS_RMDIR, OPS_RENAME, OPS_LINK, OPS_CHMOD, OPS_SYMLINK, OPS_HASH, OPS_SYNC
};

struct opscript;

/* Read the script at path.  NULL if it cannot be read or has errors, each printed to stderr as
 * "file:line: message". */
struct opscript *opscript_load(const char *path);
void opscript_free(struct opscript *s);

int opscript_count(const struct opscript *s);
/* Of operation i (0 to count-1): */
int opscript_kind(const struct opscript *s, int i);
int opscript_line(const struct opscript *s, int i);           /* its line in the file */
const char *opscript_text(const struct opscript *s, int i);   /* the operation, single blanks */
const char *opscript_path(const struct opscript *s, int i);   /* first path ("" if none) */
const char *opscript_path2(const struct opscript *s, int i);  /* second path ("" if none) */
int opscript_perm(const struct opscript *s, int i);           /* create ocreat mkdir chmod */
/* write, verify: 0 the offset, 1 the length, 2 the seed; trunc: 0 the size */
unsigned long long opscript_num(const struct opscript *s, int i, int k);

#endif /* OPSCRIPT_H */
