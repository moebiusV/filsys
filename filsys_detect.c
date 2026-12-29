/* filsys_detect.c - autodetect an edition + geometry at a fixed offset.
 *
 * The read-only probes live in the backends (v7fs.c/v1fs.c/pdp7fs.c, exposed
 * through each edition's ops->probe); this file is the thin wrapper mount/fsck
 * call: probe every edition at `offset`, in the same precedence order findfs
 * uses (magic/V8 first, then the heuristic V7/32V/Coherent/BSD probes), and map
 * the winning equivalence class to a FILSYS_* edition plus geometry.
 *
 * SPDX-License-Identifier: ISC
 */
#include "filsys_sys.h"

#include "filsys.h"
#include "filsys_ops.h"
#include "v7fs.h"

static int edition_is_strong(const filsys_format_t *f) {
    filsys_desc_t d = filsys_getformat(f->edition);
    return d.sb_decode != NULL || d.magic != 0;
}

static const char *conf_name(filsys_probe_conf_t c) {
    switch (c) {
    case FILSYS_PROBE_MAGIC:      return "magic";
    case FILSYS_PROBE_STRUCTURAL: return "structural";
    case FILSYS_PROBE_HEURISTIC:  return "heuristic";
    default:                      return "unknown";
    }
}
/* FILSYS_TEXT_MISMATCH holds the "volume is <class> (<conf> match)" message,
 * so the tools can tell the user what the volume actually is under a wrong -v;
 * FILSYS_TEXT_NEAR the near misses of the last search, each with its reason,
 * for verbose use. */

/* whether the near misses already name `class` (a kernel may have no strstr) */
static int near_named(const char *class, size_t len) {
    const char *near_buf = filsys_text(FILSYS_TEXT_NEAR);
    size_t n = strlen(class);
    for (size_t i = 0; i + n <= len; i++)
        if (!memcmp(near_buf + i, class, n))
            return 1;
    return 0;
}

static void near_add(const char *class, const char *why) {
    char *near_buf = filsys_text(FILSYS_TEXT_NEAR);
    size_t len = strlen(near_buf);
    if (!why || near_named(class, len) || len + 1 >= FILSYS_TEXT_LEN)
        return;
    snprintf(near_buf + len, FILSYS_TEXT_LEN - len, "%s %s (%s)",
             len ? "," : "nearest:",
             class, why);
}

/* Map a probe's equivalence class to a FILSYS_* edition + geometry, honouring
 * `filter` (FILSYS_UNIX/-1 = the canonical, earliest member; else must be one
 * of the class's candidate editions).  Returns 0 or -1 with *why. */
static int resolve_class(const char *class, const filsys_probe_t *res,
                         int filter, filsys_detect_t *out, const char **why)
{
    int candidates[3] = { -1, -1, -1 };
    uint32_t blocksize = res->blocksize;
    int freemap = res->freemap;
    const char *byteorder = res->byteorder;
    /* little-endian 1K and 4K volumes are also what V9 on a VAX wrote */
    int v9_vax = byteorder && !strcmp(byteorder, "le") ? FILSYS_V9 : -1;

    if (!strcmp(class, "v1, v2 or v3"))      { candidates[0] = FILSYS_V1; blocksize = 512; }
    else if (!strcmp(class, "v4, v5, v6 or usgpg3")) { candidates[0] = FILSYS_V6; blocksize = 512; }
    else if (!strcmp(class, "v7, sysiii or sysvr1")) { candidates[0] = FILSYS_V7; candidates[1] = FILSYS_SYSIII; blocksize = 512; }
    else if (!strcmp(class, "32V or sysiii")) { candidates[0] = FILSYS_32V; candidates[1] = FILSYS_SYSIII; blocksize = 512; }
    else if (!strcmp(class, "Coherent"))    { candidates[0] = FILSYS_COHERENT; blocksize = 512; }
    else if (!strcmp(class, "Xenix"))       { candidates[0] = FILSYS_XENIX; blocksize = 1024; }
    else if (!strcmp(class, "3BSD to 4.1BSD")) { candidates[0] = FILSYS_BSD41; blocksize = 1024; }
    else if (!strcmp(class, "2.9BSD"))      { candidates[0] = FILSYS_BSD29; blocksize = 1024; }
    else if (!strcmp(class, "2.11BSD"))     { candidates[0] = FILSYS_BSD211; blocksize = 1024; }
    else if (!strcmp(class, "2.9BSD or 2.11BSD")) { candidates[0] = FILSYS_BSD29; candidates[1] = FILSYS_BSD211; blocksize = 1024; }
    else if (!strcmp(class, "sysvr2 or sysvr3")) { candidates[0] = FILSYS_SVR2; blocksize = 0; byteorder = NULL; }
    else if (!strcmp(class, "sysvr4"))      { candidates[0] = FILSYS_SVR4; blocksize = 0; byteorder = NULL; }
    else if (!strcmp(class, "v9"))          { candidates[0] = FILSYS_V9; blocksize = 8192; }
    else if (!strcmp(class, "v8 or v10, bs=1024")) { candidates[0] = FILSYS_V8; candidates[1] = FILSYS_V10; candidates[2] = v9_vax; blocksize = 1024; freemap = FILSYS_FREEMAP_LIST; }
    else if (!strcmp(class, "v8 or v10, bs=4096, bitmap")) { candidates[0] = FILSYS_V8; candidates[1] = FILSYS_V10; candidates[2] = v9_vax; blocksize = 4096; freemap = FILSYS_FREEMAP_BITMAP; }
    else if (!strcmp(class, "v10, bs=4096, bigmap")) { candidates[0] = FILSYS_V10; blocksize = 4096; freemap = FILSYS_FREEMAP_BIGMAP; }
    else if (!strcmp(class, "UFS1"))        { candidates[0] = FILSYS_UFS1; blocksize = 0; }
    else if (!strcmp(class, "UFS2"))        { candidates[0] = FILSYS_UFS2; blocksize = 0; }
    else if (!strcmp(class, "PDP-7"))       { candidates[0] = FILSYS_PDP7; blocksize = 0; }
    else {
        if (why)
            *why = !strcmp(class, "AFS") ? "AFS bitmap free list is not supported"
                                         : "unrecognised filesystem";
        return -1;
    }

    int edition = candidates[0];
    out->neditions = 0;
    if (filter < 0 || filter == FILSYS_UNIX)
        for (int k = 0; k < 3; k++)
            if (candidates[k] >= 0)
                out->editions[out->neditions++] = candidates[k];
    if (filter >= 0 && filter != FILSYS_UNIX) {
        edition = -1;
        for (int k = 0; k < 3 && candidates[k] >= 0; k++)
            if (candidates[k] == filter) { edition = filter; break; }
        if (edition < 0) {
            if (why) {
                char *mismatch_buf = filsys_text(FILSYS_TEXT_MISMATCH);
                snprintf(mismatch_buf, FILSYS_TEXT_LEN,
                         "volume is %s (%s match), not the requested edition",
                         class, conf_name(res->conf));
                *why = mismatch_buf;
            }
            return -1;
        }
    }

    out->edition   = edition;
    out->blocksize = blocksize;
    out->freemap   = freemap;
    out->byteorder = byteorder;
    out->packing   = (edition == FILSYS_PDP7) ? res->packing : NULL;
    out->conf      = res->conf;
    out->note      = res->note;
    memcpy(out->marks, res->marks, sizeof out->marks);
    out->systems = res->systems;
    return 0;
}

/* The block sizes to try for one edition: the descriptor's own for the byte-
 * addressed formats, and the full V8-family range (1024/4096 for V8/V10, 8192
 * for V9) for the rearranged-superblock editions, whose block size is chosen
 * per volume rather than fixed by the edition. */
static int edition_bsizes(const filsys_format_t *f, int sizes[3]) {
    filsys_desc_t d = filsys_getformat(f->edition);
    if (!d.sb_decode) {
        sizes[0] = (int)d.bsize;
        return 1;
    }
    if (f->edition == FILSYS_V9) {
        sizes[0] = 8192;            /* Sun-3 */
        sizes[1] = 1024; sizes[2] = 4096;   /* VAX, as V8 */
        return 3;
    }
    sizes[0] = 1024; sizes[1] = 4096;
    return 2;   /* V8 / V10 */
}

/* One edition's probe needs a filsys_edition_t: desc, a scratch one, too large
 * for a kernel's stack. */
/* The hits of an exhaustive search: every (edition, geometry) some probe
 * accepts, for filsys_identify to judge. */
typedef struct {
    filsys_detect_t *c;
    int max, n;
} detect_set;

static void detect_keep(detect_set *set, const filsys_detect_t *d) {
    for (int k = 0; k < (d->neditions ? d->neditions : 1); k++) {
        int e = d->neditions ? d->editions[k] : d->edition, seen = 0;
        for (int i = 0; i < set->n; i++)
            seen |= set->c[i].edition == e && set->c[i].blocksize == d->blocksize;
        if (seen || set->n == set->max)
            continue;
        set->c[set->n] = *d;
        /* System III found beside V7 is the PDP-11's, V7's packing */
        for (int v = 0; v < d->neditions; v++)
            if (e == FILSYS_SYSIII && d->editions[v] == FILSYS_V7)
                set->c[set->n].arch = "pdp11";
        set->c[set->n++].edition = e;
    }
}

/* What one edition's probe works in, too large for a kernel's stack. */
typedef struct {
    filsys_edition_t desc;
    filsys_probe_t res;
} probe_scratch;

static int detect_with(probe_scratch *ps, filsys_detect_t *out,
                       const filsys_io_t *io, int fd, void *io_state,
                       uint64_t imgsize, uint64_t offset, uint64_t size,
                       int filter, const char **why, detect_set *set)
{
    filsys_edition_t *desc = &ps->desc;
    filsys_probe_t *res = &ps->res;
    if (why)
        *why = NULL;
    memset(out, 0, sizeof *out);
    filsys_text(FILSYS_TEXT_NEAR)[0] = 0;
    for (int pass = 0; pass < 2; pass++) {
        for (size_t i = 0; ; i++) {
            const filsys_format_t *f = filsys_format_nth(i);
            if (!f)
                break;
            memset(desc, 0, sizeof *desc);
            desc->desc = filsys_getformat(f->edition);
            if (!desc->desc.ops)
                continue;
            if ((pass == 0) != edition_is_strong(f))
                continue;
            /* Do not report an edition that cannot be opened in a slice. */
            if (io_state && !desc->desc.ops->transport)
                continue;
            if (f->edition == FILSYS_PDP7) {
                /* word-addressed: only a surface-0 image is reachable here */
                if (offset != 0)
                    continue;
                desc->fd = fd;
                desc->io = io;
                memset(res, 0, sizeof *res);
                /* The probe also tries surface 1 (a two-surface RB09 dump),
                 * but a filesystem there is at its own offset, not this one:
                 * taking it here named a V7 disk PDP-7. */
                if (desc->desc.ops->probe(desc, io, offset, 0, size, res) == 1 &&
                    res->base == 0) {
                    int rc = resolve_class(res->class, res, filter, out, why);
                    if (!set)
                        return rc;
                    if (rc == 0)
                        detect_keep(set, out);
                }
                continue;
            }
            int sizes[3];
            int ns = edition_bsizes(f, sizes);
            for (int b = 0; b < ns; b++) {
                int bsize = sizes[b];
                if (filsys_mod(offset, (uint32_t)bsize) != 0 ||
                    offset + (uint64_t)bsize > size)
                    continue;
                desc->fd = fd;
                desc->io = io;
                desc->io_state = io_state;
                desc->imgsize = imgsize;
                memset(res, 0, sizeof *res);
                int hit = desc->desc.ops->probe(desc, io, offset, bsize, size, res);
                if (hit == 1) {
                    int rc = resolve_class(res->class, res, filter, out, why);
                    if (!set)
                        return rc;
                    if (rc == 0)
                        detect_keep(set, out);
                }
                if (hit == 2 && res->class)
                    near_add(res->class, res->why);
            }
        }
    }
    if (why)
        *why = "no filesystem recognised at this offset";
    return -1;
}

int filsys_detect_via(filsys_detect_t *out, const filsys_io_t *io, int fd,
                      void *io_state, uint64_t imgsize, uint64_t offset,
                      uint64_t size, int filter, const char **why)
{
    probe_scratch *desc = filsys_alloc(FILSYS_AL_SCRATCH, sizeof *desc, 1);
    if (!desc) {
        if (why)
            *why = "out of memory";
        return -1;
    }
    int rc = detect_with(desc, out, io, fd, io_state, imgsize, offset, size,
                         filter, why, NULL);
    filsys_free(FILSYS_AL_SCRATCH, desc, sizeof *desc);
    return rc;
}

int filsys_detect_all_via(filsys_detect_t *c, int max, const filsys_io_t *io,
                          int fd, void *io_state, uint64_t imgsize,
                          uint64_t offset, uint64_t size)
{
    probe_scratch *desc = filsys_alloc(FILSYS_AL_SCRATCH, sizeof *desc, 1);
    filsys_detect_t *one = filsys_alloc(FILSYS_AL_SCRATCH, sizeof *one, 1);
    detect_set set = { c, max, 0 };
    const char *why = NULL;
    if (desc && one)
        (void)detect_with(desc, one, io, fd, io_state, imgsize, offset, size,
                          FILSYS_UNIX, &why, &set);
    if (desc)
        filsys_free(FILSYS_AL_SCRATCH, desc, sizeof *desc);
    if (one)
        filsys_free(FILSYS_AL_SCRATCH, one, sizeof *one);
    return set.n;
}

/* "could be v7|sysiii", kept for the caller of a mount */
static const char *edition_name(int edition) {
    for (size_t i = 0; ; i++) {
        const filsys_format_t *f = filsys_format_nth(i);
        if (!f || f->edition == edition)
            return f ? f->name : "?";
    }
}

static int v8_family(int e) {
    return e == FILSYS_V8 || e == FILSYS_V9 || e == FILSYS_V10;
}

/* What the readings c[0..n) have in common, naming them in FILSYS_TEXT_ALIKE. */
static int tie_of(const filsys_detect_t *c, int n) {
    char *alike_buf = filsys_text(FILSYS_TEXT_ALIKE);
    size_t len = 0;
    int names = 0, v8 = 1, sysiii = 0, other = 0, base = 0;
    for (int i = 0; i < n; i++) {
        int e = c[i].edition, seen = 0;
        for (int k = 0; k < i; k++)
            seen |= c[k].edition == e;
        v8 &= v8_family(e) && c[i].blocksize == c[0].blocksize &&
              c[i].freemap == c[0].freemap;
        if (seen || len >= FILSYS_TEXT_LEN)
            continue;
        if (e == FILSYS_SYSIII)
            sysiii++;
        else if (e == FILSYS_V7 || e == FILSYS_32V)
            base++;
        else
            other++;
        len += (size_t)snprintf(alike_buf + len, FILSYS_TEXT_LEN - len, "%s%s",
                                names++ ? "|" : "could be ", edition_name(e));
    }
    if (names == 1)
        return FILSYS_TIE_NONE;
    if (v8)
        return FILSYS_TIE_MODES;
    if (sysiii == 1 && base == 1 && !other)
        return FILSYS_TIE_SUPER;
    return -1;
}

int filsys_detect_tie(const filsys_detect_t *c, int n, const char **why)
{
    int tie = tie_of(c, n);
    if (why)
        *why = tie == FILSYS_TIE_NONE ? NULL : filsys_text(FILSYS_TEXT_ALIKE);
    return tie;
}

int filsys_detect_editions(const filsys_detect_t *d, char *buf, size_t n) {
    size_t len = 0;
    if (n)
        buf[0] = 0;
    for (int k = 0; k < d->neditions && len < n; k++)
        len += (size_t)snprintf(buf + len, n - len, "%s%s", k ? "|" : "",
                                filsys_getformat(d->editions[k]).name);
    return d->neditions;
}

const char *filsys_detect_near_misses(void) {
    return filsys_text(FILSYS_TEXT_NEAR);
}
