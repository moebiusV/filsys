/*
** The first part of this file is from skalibs (https://skarnet.org/software/skalibs/), ISC licence:
**
** Copyright (c) 2011-2024 Laurent Bercot <ska-skaware@skarnet.org>
**
** Permission to use, copy, modify, and distribute this software for any
** purpose with or without fee is hereby granted, provided that the above
** copyright notice and this permission notice appear in all copies.
**
** THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
** WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
** MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
** ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
** WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
** ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
** OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
**
** The functions are as skalibs has them; only their #include lines are gathered here.  The checked calls after them are
** hbnf's.
*/
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hbnf_skalibs.h"

/* from skalibs/alloc.h and skalibs/stralloc.h */
typedef struct stralloc_s stralloc, *stralloc_ref ;
struct stralloc_s
{
  char *s ;
  size_t len ;
  size_t a ;
} ;

extern void *alloc (size_t) ;
extern int alloc_realloc (char **, size_t) ;
extern int stralloc_ready_tuned (stralloc *, size_t, size_t, size_t, size_t) ;
extern int stralloc_readyplus_tuned (stralloc *, size_t, size_t, size_t, size_t) ;
#define alloc_re(p, old, new) alloc_realloc(p, new)   /* skalibs/alloc.h */

/* skalibs 2.14.3.0, src/libstddjb/alloc.c */
void *alloc (size_t n)
{
  return malloc(n ? n : 1) ;
}

/* skalibs 2.14.3.0, src/libstddjb/alloc_realloc.c */
int alloc_realloc (char **x, size_t n)
{
  char *y = n ? realloc(*x, n) : alloc(0) ;
  if (!y) return 0 ;
  if (!n) free(*x) ;
  *x = y ;
  return 1 ;
}

/* skalibs 2.14.3.0, src/libstddjb/stralloc_ready_tuned.c */
int stralloc_ready_tuned (stralloc *sa, size_t n, size_t base, size_t a, size_t b)
{
  size_t t ;
  if (!b) return (errno = EINVAL, 0) ;
  t = n + base + a * n / b ;
  if (t < n) return (errno = ERANGE, 0) ;
  if (!sa->s)
  {
    sa->s = alloc(t) ;
    if (!sa->s) return 0 ;
    sa->a = t ;
  }
  else if (n > sa->a)
  {
    if (!alloc_re(&sa->s, sa->a, t)) return 0 ;
    sa->a = t ;
  }
  return 1 ;
}

/* skalibs 2.14.3.0, src/libstddjb/stralloc_readyplus_tuned.c */
int stralloc_readyplus_tuned (stralloc *sa, size_t n, size_t base, size_t a, size_t b)
{
  size_t newlen = sa->len + n ;
  return newlen < sa->len ?
    (errno = ERANGE, 0) :
    stralloc_ready_tuned(sa, newlen, base, a, b) ;
}

/* ---- hbnf's checked calls ------------------------------------------------- */

static void die(void) {
    fputs("hbnf: out of memory\n", stderr);
    exit(1);
}

void *hbnf_renew(void *x, size_t n, size_t size) {
    char *c = (char *)x;
    if (size && n > (size_t)-1 / size) die();
    if (!alloc_realloc(&c, n * size)) die();
    return c;
}

void *hbnf_new(size_t n, size_t size) { return hbnf_renew(NULL, n, size); }

void *hbnf_grow(void *x, size_t *cap, size_t need, size_t size) {
    size_t c = *cap ? *cap : 8;
    if (x && need <= *cap) return x;
    while (c < need) c = c > (size_t)-1 / 2 ? need : c * 2;
    x = hbnf_renew(x, c, size);
    *cap = c;
    return x;
}

void hbnf_readyplus(char **s, size_t *a, size_t len, size_t n) {
    stralloc sa;
    sa.s = *s;  sa.len = len;  sa.a = *s ? *a : 0;
    if (!stralloc_readyplus_tuned(&sa, n, 8, 1, 8)) die();
    *s = sa.s;  *a = sa.a;
}
