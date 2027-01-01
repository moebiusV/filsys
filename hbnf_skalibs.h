/* What the parsers hbnf generates use for memory: checked calls on functions of skalibs (both in hbnf_skalibs.c, with
   their licence).  Compile that file and link it with the parser; nothing of skalibs has to be installed. */
#ifndef HBNF_SKALIBS_H
#define HBNF_SKALIBS_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* These never return NULL and never wrap a size: they stop the program ("hbnf: out of memory"). */
void *hbnf_renew(void *x, size_t n, size_t size);                    /* x, or nothing, made n * size bytes */
void *hbnf_new(size_t n, size_t size);
void *hbnf_grow(void *x, size_t *cap, size_t need, size_t size);     /* x of *cap items made to hold need, doubling */
void hbnf_readyplus(char **s, size_t *a, size_t len, size_t n);      /* room for n more after len of *a bytes */

#ifdef __cplusplus
}
#endif

#endif
