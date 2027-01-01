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

/* One row for each class: the editions it may be, the earliest first (-1 for
 * none), and the geometry the class fixes. */
enum {
    CL_V9_IF_LE = 1,        /* little-endian, it is what V9 on a VAX wrote too */
    CL_BYTEORDER = 2,       /* the edition's own byte order stands */
};
static const struct {
    const char *name;
    int edition[2];
    uint32_t blocksize;
    int freemap;            /* -1: as probed */
    uint8_t how;
} classes[FILSYS_CLASSES] = {
    [FILSYS_CLASS_V1] = { "v1 (v2, v3)", { FILSYS_V1, -1 }, 512, -1, 0 },
    [FILSYS_CLASS_V6] = { "v6 (v4, v5, usgpg3)", { FILSYS_V6, -1 }, 512, -1, 0 },
    [FILSYS_CLASS_V7] = { "v7 (sysvr1) or sysiii", { FILSYS_V7, FILSYS_SYSIII }, 512, -1, 0 },
    [FILSYS_CLASS_32V] = { "vax32 or sysiii", { FILSYS_32V, FILSYS_SYSIII }, 512, -1, 0 },
    [FILSYS_CLASS_COHERENT] = { "Coherent", { FILSYS_COHERENT, -1 }, 512, -1, 0 },
    [FILSYS_CLASS_XENIX] = { "Xenix", { FILSYS_XENIX, -1 }, 1024, -1, 0 },
    [FILSYS_CLASS_BSD41] = { "bsd41 (3bsd, 4bsd)", { FILSYS_BSD41, -1 }, 1024, -1, 0 },
    [FILSYS_CLASS_BSD29] = { "2.9BSD", { FILSYS_BSD29, -1 }, 1024, -1, 0 },
    [FILSYS_CLASS_BSD211] = { "2.11BSD", { FILSYS_BSD211, -1 }, 1024, -1, 0 },
    [FILSYS_CLASS_BSD29_211] = { "2.9BSD or 2.11BSD", { FILSYS_BSD29, FILSYS_BSD211 },
                                 1024, -1, 0 },
    [FILSYS_CLASS_SVR2] = { "sysvr2 (sysvr3)", { FILSYS_SVR2, -1 }, 0, -1, CL_BYTEORDER },
    [FILSYS_CLASS_SVR4] = { "sysvr4", { FILSYS_SVR4, -1 }, 0, -1, CL_BYTEORDER },
    [FILSYS_CLASS_AFS] = { "AFS", { -1, -1 }, 0, -1, 0 },
    [FILSYS_CLASS_V8_1K] = { "v8 or v10, bs=1024", { FILSYS_V8, FILSYS_V10 }, 1024,
                             FILSYS_FREEMAP_LIST, CL_V9_IF_LE },
    [FILSYS_CLASS_V8_4K] = { "v8 or v10, bs=4096, bitmap", { FILSYS_V8, FILSYS_V10 }, 4096,
                             FILSYS_FREEMAP_BITMAP, CL_V9_IF_LE },
    [FILSYS_CLASS_V9] = { "v9", { FILSYS_V9, -1 }, 8192, -1, 0 },
    [FILSYS_CLASS_V10_BIGMAP] = { "v10, bs=4096, bigmap", { FILSYS_V10, -1 }, 4096,
                                  FILSYS_FREEMAP_BIGMAP, 0 },
    [FILSYS_CLASS_V8_DAMAGED] = { "v8", { -1, -1 }, 0, -1, 0 },
    [FILSYS_CLASS_UFS1] = { "UFS1", { FILSYS_UFS1, -1 }, 0, -1, 0 },
    [FILSYS_CLASS_UFS2] = { "UFS2", { FILSYS_UFS2, -1 }, 0, -1, 0 },
    [FILSYS_CLASS_PDP7] = { "PDP-7", { FILSYS_PDP7, -1 }, 0, -1, 0 },
    [FILSYS_CLASS_RETROBSD] = { "RetroBSD", { FILSYS_RETROBSD, -1 }, 1024, -1, 0 },
};

void filsys_probe_class(filsys_probe_t *res, filsys_class_t id) {
    res->id = id;
    res->class = classes[id].name;
}

/* Map a probe's class to a FILSYS_* edition + geometry, honouring `filter`
 * (FILSYS_UNIX/-1 = the canonical, earliest member; else must be one of the
 * class's candidate editions).  Returns 0 or -1 with *why. */
static int resolve_class(const filsys_probe_t *res, int filter,
                         filsys_detect_t *out, const char **why)
{
    filsys_class_t id = res->id;
    if (id == FILSYS_CLASS_NONE || classes[id].edition[0] < 0) {
        if (why)
            *why = id == FILSYS_CLASS_AFS ? "AFS bitmap free list is not supported"
                                          : "unrecognised filesystem";
        return -1;
    }
    const char *class = classes[id].name;
    int candidates[3] = { classes[id].edition[0], classes[id].edition[1], -1 };
    uint32_t blocksize = classes[id].blocksize ? classes[id].blocksize
                                               : res->blocksize;
    int freemap = classes[id].freemap < 0 ? res->freemap : classes[id].freemap;
    const char *byteorder = classes[id].how & CL_BYTEORDER ? NULL : res->byteorder;
    if ((classes[id].how & CL_V9_IF_LE) && byteorder && !strcmp(byteorder, "le"))
        candidates[candidates[1] < 0 ? 1 : 2] = FILSYS_V9;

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

    out->edition    = edition;
    out->blocksize  = blocksize;
    out->freemap    = freemap;
    out->byteorder  = byteorder;
    out->arch       = res->arch;
    out->packing    = (edition == FILSYS_PDP7) ? res->packing : NULL;
    out->conf       = res->conf;
    out->note       = res->note;
    memcpy(out->marks, res->marks, sizeof out->marks);
    out->systems    = res->systems;
    out->bitmap     = (uint8_t)res->bitmap;
    out->readonly   = (uint8_t)res->readonly;
    out->isize      = res->isize;
    out->fsize      = res->fsize;
    out->segs       = res->segs;
    out->class_name = class;
    return 0;
}

/* The block sizes to try for one edition: the descriptor's own for the byte-
 * addressed formats, and the full V8-family range (1024/4096 for V8/V10, 8192
 * for V9) for the rearranged-superblock editions, whose block size is chosen
 * per volume rather than fixed by the edition. */
static int edition_bsizes(const filsys_format_t *f, int sizes[3]) {
    filsys_desc_t d = filsys_getformat(f->edition);
    if (!sb_is_v8(&d)) {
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
/* Non-default (edition, arch) layouts that mkfs -a can produce on magic-free
 * formats.  Magic-bearing formats (SysV, Xenix, UFS) detect byte order and
 * packing directly inside their probe. */
static const struct {
    int edition;
    const char *arch;
} extra_arches[] = {
    { FILSYS_V7,     "68k"  },   /* big-endian, 2-byte aligned (also covers sysiii -a 68k) */
    { FILSYS_SYSIII, "3b20" },   /* big-endian, 4-byte aligned */
};

static int str_eq(const char *a, const char *b) {
    if (!a && !b)
        return 1;
    if (!a || !b)
        return 0;
    return !strcmp(a, b);
}

/* The hits of an exhaustive search: every (edition, geometry, arch) some probe
 * accepts, for filsys_identify to judge. */
typedef struct {
    filsys_detect_t *c;
    int max, n;
    int unsupported;            /* an unsupported class (e.g. AFS) matched */
    const char *unsupported_why;
    const char *first_class;    /* strongest hit's class, for mismatch text */
    filsys_probe_conf_t first_conf;
    int first_hit;
} detect_set;

static void detect_keep(detect_set *set, const filsys_detect_t *d) {
    if (!set->first_hit || d->conf > set->first_conf) {
        set->first_hit = 1;
        set->first_class = d->class_name;
        set->first_conf = d->conf;
    }
    for (int k = 0; k < (d->neditions ? d->neditions : 1); k++) {
        int e = d->neditions ? d->editions[k] : d->edition, seen = 0;
        const char *arch = d->arch;
        /* System III found beside V7 uses V7's packing (PDP-11 by default) */
        if (!arch)
            for (int v = 0; v < d->neditions; v++)
                if (e == FILSYS_SYSIII && d->editions[v] == FILSYS_V7)
                    arch = "pdp11";
        for (int i = 0; i < set->n; i++)
            seen |= set->c[i].edition == e &&
                    set->c[i].blocksize == d->blocksize &&
                    set->c[i].freemap == d->freemap &&
                    str_eq(set->c[i].byteorder, d->byteorder) &&
                    str_eq(set->c[i].arch, arch) &&
                    str_eq(set->c[i].packing, d->packing);
        if (seen || set->n == set->max)
            continue;
        set->c[set->n] = *d;
        set->c[set->n].arch = arch;
        set->c[set->n++].edition = e;
    }
}

/* What one edition's probe works in, too large for a kernel's stack. */
typedef struct {
    filsys_edition_t desc;
    filsys_probe_t res;
} probe_scratch;

static void probe_format_with(probe_scratch *ps, const filsys_format_t *f,
                              const char *varch, const filsys_io_t *io, int fd,
                              void *io_state, uint64_t imgsize, uint64_t offset,
                              uint64_t size, detect_set *set, filsys_detect_t *one) {
    filsys_edition_t *desc = &ps->desc;
    filsys_probe_t *res = &ps->res;
    memset(desc, 0, sizeof *desc);
    desc->desc = filsys_getformat(f->edition);
    if (!desc->desc.ops)
        return;
    if (varch && filsys_arch_layout(&desc->desc, varch, NULL) != 0)
        return;
    if (f->edition == FILSYS_PDP7) {
        desc->fd = fd;
        desc->io = io;
        desc->io_state = io_state;
        memset(res, 0, sizeof *res);
        /* The probe also tries surface 1 (a two-surface RB09 dump),
         * but a filesystem there is at its own offset, not this one:
         * taking it here named a V7 disk PDP-7. */
        if (desc->desc.ops->probe(desc, io, offset, 0, size, res) == 1 &&
            res->base == offset) {
            const char *rwhy = NULL;
            if (resolve_class(res, FILSYS_UNIX, one, &rwhy) == 0)
                detect_keep(set, one);
        }
        return;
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
            const char *rwhy = NULL;
            if (!res->arch && varch)
                res->arch = varch;
            if (resolve_class(res, FILSYS_UNIX, one, &rwhy) == 0)
                detect_keep(set, one);
            else if (!set->unsupported) {
                set->unsupported = 1;
                set->unsupported_why = rwhy;
            }
        }
        if (hit == 2 && res->class)
            near_add(res->class, res->why);
    }
}

static void detect_collect(probe_scratch *ps, filsys_detect_t *one,
                           const filsys_io_t *io, int fd, void *io_state,
                           uint64_t imgsize, uint64_t offset, uint64_t size,
                           detect_set *set) {
    filsys_text(FILSYS_TEXT_NEAR)[0] = 0;
    for (int pass = 0; pass < 2; pass++) {
        for (size_t i = 0; ; i++) {
            const filsys_format_t *f = filsys_format_nth(i);
            if (!f)
                break;
            if ((pass == 0) != edition_is_strong(f))
                continue;
            probe_format_with(ps, f, NULL, io, fd, io_state, imgsize, offset,
                              size, set, one);
            if (pass == 1) {
                for (size_t a = 0; a < sizeof extra_arches / sizeof extra_arches[0]; a++)
                    if (extra_arches[a].edition == f->edition)
                        probe_format_with(ps, f, extra_arches[a].arch, io, fd,
                                          io_state, imgsize, offset, size, set, one);
            }
        }
    }
}

int filsys_detect_via(filsys_detect_t *out, const filsys_io_t *io, int fd,
                      void *io_state, uint64_t imgsize, uint64_t offset,
                      uint64_t size, int filter, const char **why)
{
    if (why)
        *why = NULL;
    memset(out, 0, sizeof *out);
    probe_scratch *ps = filsys_alloc(FILSYS_AL_SCRATCH, sizeof *ps, 1);
    filsys_detect_t *c = filsys_alloc(FILSYS_AL_SCRATCH, FILSYS_CANDIDATES * sizeof *c, 1);
    filsys_detect_t *one = filsys_alloc(FILSYS_AL_SCRATCH, sizeof *one, 1);
    if (!ps || !c || !one) {
        if (ps) filsys_free(FILSYS_AL_SCRATCH, ps, sizeof *ps);
        if (c) filsys_free(FILSYS_AL_SCRATCH, c, FILSYS_CANDIDATES * sizeof *c);
        if (one) filsys_free(FILSYS_AL_SCRATCH, one, sizeof *one);
        if (why)
            *why = "out of memory";
        return -1;
    }
    detect_set set = { c, FILSYS_CANDIDATES, 0, 0, NULL, NULL, FILSYS_PROBE_NONE, 0 };
    detect_collect(ps, one, io, fd, io_state, imgsize, offset, size, &set);
    int rc = -1;
    if (set.n > 0) {
        int want_any = filter < 0 || filter == FILSYS_UNIX;
        int pick = -1;
        if (want_any) {
            pick = 0;
            for (int i = 1; i < set.n; i++)
                if (c[i].conf > c[pick].conf)
                    pick = i;
        } else {
            for (int i = 0; i < set.n; i++)
                if (c[i].edition == filter) {
                    pick = i;
                    break;
                }
        }
        if (pick >= 0) {
            *out = c[pick];
            if (!want_any)
                out->neditions = 0;
            rc = 0;
        } else if (why) {
            char *mismatch_buf = filsys_text(FILSYS_TEXT_MISMATCH);
            snprintf(mismatch_buf, FILSYS_TEXT_LEN,
                     "volume is %s (%s match), not the requested edition",
                     set.first_class ? set.first_class : "another format",
                     conf_name(set.first_conf));
            *why = mismatch_buf;
        }
    } else if (why) {
        *why = set.unsupported ? set.unsupported_why
                               : "no filesystem recognised at this offset";
    }
    filsys_free(FILSYS_AL_SCRATCH, ps, sizeof *ps);
    filsys_free(FILSYS_AL_SCRATCH, c, FILSYS_CANDIDATES * sizeof *c);
    filsys_free(FILSYS_AL_SCRATCH, one, sizeof *one);
    return rc;
}

int filsys_detect_all_via(filsys_detect_t *c, int max, const filsys_io_t *io,
                          int fd, void *io_state, uint64_t imgsize,
                          uint64_t offset, uint64_t size)
{
    probe_scratch *desc = filsys_alloc(FILSYS_AL_SCRATCH, sizeof *desc, 1);
    filsys_detect_t *one = filsys_alloc(FILSYS_AL_SCRATCH, sizeof *one, 1);
    detect_set set = { c, max, 0, 0, NULL, NULL, FILSYS_PROBE_NONE, 0 };
    if (desc && one)
        detect_collect(desc, one, io, fd, io_state, imgsize, offset, size, &set);
    if (desc)
        filsys_free(FILSYS_AL_SCRATCH, desc, sizeof *desc);
    if (one)
        filsys_free(FILSYS_AL_SCRATCH, one, sizeof *one);
    return set.n;
}

/* Locate a PDP-7 filesystem on surface 0 or surface 1 starting at `offset`
 * (for raw disk scanners like findfs).  Sets *at to the byte offset of the
 * matched surface.  1 if found, 0 otherwise. */
int filsys_detect_pdp7_surface(filsys_detect_t *out, uint64_t *at,
                               const filsys_io_t *io, int fd, void *io_state,
                               uint64_t offset, uint64_t size)
{
    probe_scratch *ps = filsys_alloc(FILSYS_AL_SCRATCH, sizeof *ps, 1);
    if (!ps)
        return 0;
    int found = 0;
    memset(out, 0, sizeof *out);
    ps->desc.desc = filsys_getformat(FILSYS_PDP7);
    ps->desc.fd = fd;
    ps->desc.io = io;
    ps->desc.io_state = io_state;
    if (ps->desc.desc.ops &&
        ps->desc.desc.ops->probe(&ps->desc, io, offset, 0, size, &ps->res) == 1) {
        const char *why = NULL;
        if (resolve_class(&ps->res, FILSYS_UNIX, out, &why) == 0) {
            if (at)
                *at = ps->res.base;
            found = 1;
        }
    }
    filsys_free(FILSYS_AL_SCRATCH, ps, sizeof *ps);
    return found;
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
