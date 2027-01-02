/* public.c - filsys.h's calls for a program that did not name a volume by
 * everything about it: the options, identification, disk labels and making a
 * volume.  Each is the library's own call (filsys_ops.h) behind an opaque
 * handle, so that the structs it takes can change.
 *
 * SPDX-License-Identifier: ISC
 */
#ifdef HAVE_CONFIG_H
#include "config.h"
#endif
#include "filsys_ops.h"
#include "ffs.h"
#include "pdp7fs.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>

/* ---- options -------------------------------------------------------------- */

struct filsys_opts {
    int       edition, slice, force, nolock, off_set;
    int       freemap;          /* -1: not given */
    uint32_t  blocksize;        /* 0: not given */
    uint64_t  offset;           /* bytes */
    char      label[16], arch[8], packing[12], codec[8], system[16], byteorder[4];
    filsys_bno_t *bad;
    uint32_t  nbad;
    uint8_t  *boot;             /* V7_MAXBSIZE bytes, or NULL */
};

filsys_opts_t *filsys_opts_new(void) {
    filsys_opts_t *o = calloc(1, sizeof *o);
    if (o) {
        o->edition = FILSYS_UNIX;
        o->slice = FILSYS_SLICE_NONE;
        o->freemap = -1;
    }
    return o;
}

void filsys_opts_free(filsys_opts_t *o) {
    if (!o)
        return;
    free(o->bad);
    free(o->boot);
    free(o);
}

/* A whole number up to `max`: 0, or -EINVAL. */
static int number(const char *s, uint64_t max, uint64_t *out) {
    char *end = NULL;
    if (*s < '0' || *s > '9')
        return -EINVAL;
    errno = 0;
    unsigned long long v = strtoull(s, &end, 0);
    if (*end || errno || v > max)
        return -EINVAL;
    *out = v;
    return 0;
}

static int text(char *to, size_t n, const char *from) {
    size_t len = strlen(from);
    if (len >= n)
        return -EINVAL;
    memcpy(to, from, len + 1);
    return 0;
}

static int flag(const char *s, int *out) {
    if (strcmp(s, "0") && strcmp(s, "1"))
        return -EINVAL;
    *out = *s == '1';
    return 0;
}

int filsys_opts_set(filsys_opts_t *o, const char *name, const char *value) {
    uint64_t v;
    if (!name || !value)
        return -EINVAL;
    if (!strcmp(name, "edition")) {
        int e = filsys_edition_by_name(value);
        if (e < 0)
            return -EINVAL;
        o->edition = e;
        return 0;
    }
    if (!strcmp(name, "offset")) {
        if (number(value, INT64_MAX, &o->offset))
            return -EINVAL;
        o->off_set = 1;
        return 0;
    }
    if (!strcmp(name, "slice")) {
        if (number(value, FILSYS_NSLICE - 1, &v))
            return -EINVAL;
        o->slice = (int)v;
        return 0;
    }
    if (!strcmp(name, "blocksize")) {
        if (number(value, UINT32_MAX, &v))
            return -EINVAL;
        o->blocksize = (uint32_t)v;
        return 0;
    }
    if (!strcmp(name, "freemap")) {
        if (!strcmp(value, "list"))        o->freemap = FILSYS_FREEMAP_LIST;
        else if (!strcmp(value, "bitmap")) o->freemap = FILSYS_FREEMAP_BITMAP;
        else if (!strcmp(value, "bigmap")) o->freemap = FILSYS_FREEMAP_BIGMAP;
        else return -EINVAL;
        return 0;
    }
    if (!strcmp(name, "byteorder"))
        return strcmp(value, "le") && strcmp(value, "be")
             ? -EINVAL : text(o->byteorder, sizeof o->byteorder, value);
    if (!strcmp(name, "label"))
        return filsys_label_kind_known(value)
             ? text(o->label, sizeof o->label, value) : -EINVAL;
    if (!strcmp(name, "arch"))
        return text(o->arch, sizeof o->arch, value);
    if (!strcmp(name, "packing"))
        return filsys_word_codec_by_name(value)
             ? text(o->packing, sizeof o->packing, value) : -EINVAL;
    if (!strcmp(name, "codec"))
        return filsys_data_codec_by_name(value)
             ? text(o->codec, sizeof o->codec, value) : -EINVAL;
    if (!strcmp(name, "system"))
        return filsys_flavor_by_name(value)
             ? text(o->system, sizeof o->system, value) : -EINVAL;
    if (!strcmp(name, "force"))
        return flag(value, &o->force);
    if (!strcmp(name, "nolock"))
        return flag(value, &o->nolock);
    return -EINVAL;
}

int filsys_opts_add_bad(filsys_opts_t *o, uint64_t block) {
    if (o->nbad == UINT32_MAX / 2)
        return -EFBIG;
    /* room doubles at each power of two */
    if (!(o->nbad & (o->nbad - 1))) {
        size_t room = o->nbad ? (size_t)o->nbad * 2 : 1;
        filsys_bno_t *bad = realloc(o->bad, room * sizeof *bad);
        if (!bad)
            return -ENOMEM;
        o->bad = bad;
    }
    o->bad[o->nbad++] = block;
    return 0;
}

int filsys_opts_set_boot(filsys_opts_t *o, const void *boot, size_t n) {
    if (n > V7_MAXBSIZE)
        return -EFBIG;
    if (!o->boot && !(o->boot = malloc(V7_MAXBSIZE)))
        return -ENOMEM;
    memset(o->boot, 0, V7_MAXBSIZE);
    memcpy(o->boot, boot, n);
    return 0;
}

static const char *given(const char *s) {
    return *s ? s : NULL;
}

/* ---- identification ------------------------------------------------------- */

struct filsys_id {
    struct filsys_opts o;       /* as given; its bad list and boot are not kept */
    filsys_detect_t det;
    int  slice;
    char editions[128];
    char path[];
};

int filsys_id_open(filsys_id_t **out, const char *path, const filsys_opts_t *o,
                   const char **why) {
    const char *dummy;
    if (!why)
        why = &dummy;
    *why = NULL;
    *out = NULL;
    size_t len = strlen(path);
    filsys_id_t *id = calloc(1, sizeof *id + len + 1);
    if (!id) {
        *why = "out of memory";
        return -ENOMEM;
    }
    memcpy(id->path, path, len + 1);
    if (o) {
        id->o = *o;
        id->o.bad = NULL;
        id->o.boot = NULL;
    } else {
        id->o.edition = FILSYS_UNIX;
        id->o.slice = FILSYS_SLICE_NONE;
        id->o.freemap = -1;
    }
    int rc = 0;
    id->slice = id->o.slice;
    if (id->o.off_set) {
        if (id->slice != FILSYS_SLICE_NONE || id->o.label[0]) {
            *why = "a slice or label and an offset are both given";
            rc = -EINVAL;
        }
    } else {
        int fd = open(path, O_RDONLY);
        if (fd < 0) {
            rc = -errno;
            *why = "cannot open";
        } else {
            rc = filsys_label_pick(fd, given(id->o.label), id->o.edition,
                                   &id->slice, why);
            close(fd);
        }
    }
    if (!rc)
        rc = filsys_identify_disk(&id->det, path, id->o.offset, id->slice,
                                  given(id->o.label), id->o.edition,
                                  given(id->o.system), why);
    if (rc) {
        free(id);
        return rc < -1 ? rc : -ENOENT;
    }
    filsys_detect_editions(&id->det, id->editions, sizeof id->editions);
    *out = id;
    return 0;
}

void filsys_id_close(filsys_id_t *id) {
    free(id);
}

int filsys_id_edition(const filsys_id_t *id) {
    return id->det.edition;
}

const char *filsys_id_editions(const filsys_id_t *id) {
    return id->editions;
}

const char *filsys_id_system(const filsys_id_t *id) {
    return filsys_detect_system_name(&id->det);
}

const char *filsys_id_note(const filsys_id_t *id) {
    return id->det.note;
}

int filsys_id_unsafe(const filsys_id_t *id, int writing) {
    return filsys_unsafe_tie(&id->det, writing);
}

int filsys_id_mount(filsys_t **out, const filsys_id_t *id, int readonly,
                    uid_t uid, gid_t gid, const char **why) {
    const char *dummy;
    if (!why)
        why = &dummy;
    *why = NULL;
    *out = NULL;
    if (filsys_unsafe_tie(&id->det, !readonly)) {
        *why = "more than one edition fits: name one";
        return -EINVAL;
    }
    const struct filsys_opts *o = &id->o;
    const filsys_detect_t *d = &id->det;
    filsys_geom_t geom = {
        o->blocksize ? o->blocksize : d->blocksize,
        o->freemap >= 0 ? o->freemap : d->freemap,
        o->byteorder[0] ? (char *)o->byteorder : (char *)d->byteorder,
    };
    int rc = filsys_open_disk_system(
        out, d->edition, id->path, readonly, o->offset, uid, gid,
        o->packing[0] ? o->packing : d->packing, o->arch[0] ? o->arch : d->arch,
        o->force, &geom, o->nolock, why, id->slice, given(o->label),
        o->system[0] ? o->system : filsys_detect_system_name(d));
    if (!rc && o->codec[0] && (rc = filsys_choose_codec(*out, o->codec))) {
        *why = "a codec is for the PDP-7 only";
        filsys_close(*out);
        *out = NULL;
    }
    return rc;
}

/* ---- making a volume ------------------------------------------------------ */

int filsys_make(const char *path, uint64_t blocks, const filsys_opts_t *o,
                const char **why) {
    const char *dummy;
    if (!why)
        why = &dummy;
    *why = NULL;
    if (!o || o->edition == FILSYS_UNIX) {
        *why = "no edition given";
        return -EINVAL;
    }
    if (blocks > UINT32_MAX) {
        *why = "too many blocks";
        return -EFBIG;
    }
    if (o->off_set && (o->slice != FILSYS_SLICE_NONE || o->label[0])) {
        *why = "a slice or label and an offset are both given";
        return -EINVAL;
    }
    if (o->label[0] && o->slice == FILSYS_SLICE_NONE) {
        *why = "a label with no slice";
        return -EINVAL;
    }
    filsys_desc_t fmt = filsys_getformat(o->edition);
    int v8 = o->edition == FILSYS_V8 || o->edition == FILSYS_V9 ||
             o->edition == FILSYS_V10;
    if (!v8 && (o->freemap >= 0 || o->byteorder[0] ||
                (o->blocksize && !fmt.is_ufs && !fmt.dyn_bsize))) {
        *why = "this edition's block size, free map and byte order are fixed";
        return -EINVAL;
    }
    if (!v8 && fmt.dyn_bsize && o->blocksize && o->blocksize != 512 &&
        o->blocksize != 1024 && o->blocksize != 2048) {
        *why = "the block size is 512, 1024 or 2048";
        return -EINVAL;
    }
    filsys_geom_t geom = { o->blocksize, o->freemap,
                           o->byteorder[0] ? (char *)o->byteorder : NULL };
    filsys_mkfs_opts_t m = {
        .blocks = blocks,
        .bsize = v8 ? 0 : o->blocksize,
        .packing = given(o->packing),
        .arch = given(o->arch),
        .geom = v8 && (o->blocksize || o->freemap >= 0 || o->byteorder[0]) ? &geom : NULL,
        .boot = o->boot,
        .bad = o->bad,
        .nbad = o->nbad,
        .flavor = o->system[0] ? filsys_flavor_by_name(o->system) : 0,
    };
    const char *err = NULL;
    int rc = filsys_mkfs_image(o->edition, path, o->offset, o->slice,
                               given(o->label), &m, &err);
    if (!rc)
        return 0;
    /* the reason without the newline the programs print it with */
    char *buf = filsys_text(FILSYS_TEXT_MAKE);
    const char *reason = err ? err : "failed";
    size_t n = strlen(reason);
    if (n && reason[n - 1] == '\n')
        n--;
    if (n >= FILSYS_TEXT_LEN)
        n = FILSYS_TEXT_LEN - 1;
    memmove(buf, reason, n);
    buf[n] = 0;
    *why = buf;
    return rc == FILSYS_MKFS_ASKED ? -EINVAL : -EIO;
}

/* ---- disk labels ---------------------------------------------------------- */

struct filsys_disk {
    filsys_label_t t;
    char kind[16];
};

int filsys_disk_read(filsys_disk_t **out, const char *path, const char *label,
                     const char **why) {
    const char *dummy;
    if (!why)
        why = &dummy;
    *why = NULL;
    *out = NULL;
    filsys_disk_t *d = calloc(1, sizeof *d);
    if (!d) {
        *why = "out of memory";
        return -ENOMEM;
    }
    int fd = open(path, O_RDONLY);
    int rc;
    if (fd < 0) {
        rc = -errno;
        *why = "cannot open";
    } else {
        rc = filsys_label_read(fd, label, &d->t, why);
        close(fd);
    }
    if (!rc && text(d->kind, sizeof d->kind, d->t.kind))
        rc = -EINVAL;
    if (rc) {
        free(d);
        return rc;
    }
    *out = d;
    return 0;
}

int filsys_disk_new(filsys_disk_t **out, const char *kind, const char **why) {
    const char *dummy;
    if (!why)
        why = &dummy;
    *why = NULL;
    *out = NULL;
    if (!filsys_label_kind_known(kind) || !strcmp(kind, "none")) {
        *why = "no such kind of label";
        return -EINVAL;
    }
    filsys_disk_t *d = calloc(1, sizeof *d);
    if (!d || text(d->kind, sizeof d->kind, kind)) {
        free(d);
        *why = "out of memory";
        return -ENOMEM;
    }
    d->t.kind = d->kind;
    *out = d;
    return 0;
}

int filsys_disk_write(filsys_disk_t *d, const char *path, const char **why) {
    const char *dummy;
    if (!why)
        why = &dummy;
    *why = NULL;
    int fd = open(path, O_RDWR);
    if (fd < 0) {
        *why = "cannot open";
        return -errno;
    }
    int rc = filsys_label_write(fd, d->kind, &d->t, why);
    if (close(fd) && !rc) {
        rc = -errno;
        *why = "cannot write";
    }
    return rc;
}

void filsys_disk_close(filsys_disk_t *d) {
    if (d)
        free((void *)d->t.boot);
    free(d);
}

const char *filsys_disk_kind(const filsys_disk_t *d) {
    return d->kind;
}

int filsys_disk_set(filsys_disk_t *d, const char *name, const char *value) {
    uint64_t v;
    if (!name || !value)
        return -EINVAL;
    if (!strcmp(name, "iv")) {
        const char *why = NULL;
        return filsys_label_iv(value, &d->t, &why);
    }
    if (!strcmp(name, "active") && !strcmp(value, "none")) {
        d->t.active = -1;
        return 0;
    }
    if (number(value, UINT32_MAX, &v))
        return -EINVAL;
    if (!strcmp(name, "cyls"))        d->t.cyls = (uint32_t)v;
    else if (!strcmp(name, "heads"))  d->t.heads = (uint32_t)v;
    else if (!strcmp(name, "sects"))  d->t.sects = (uint32_t)v;
    else if (!strcmp(name, "active") && v >= 1 && v <= 4) d->t.active = (int)v;
    else return -EINVAL;
    return 0;
}

int filsys_disk_set_boot(filsys_disk_t *d, const void *boot, size_t n) {
    if (!n || n > UINT32_MAX)
        return -EINVAL;
    uint8_t *copy = malloc(n);
    if (!copy)
        return -ENOMEM;
    memcpy(copy, boot, n);
    free((void *)d->t.boot);
    d->t.boot = copy;
    d->t.bootlen = (uint32_t)n;
    return 0;
}

int filsys_disk_slice(const filsys_disk_t *d, int n, uint64_t *start,
                      uint64_t *sectors, int *type) {
    if (n < 0 || n >= FILSYS_NSLICE || !(d->t.mask & (1 << n)))
        return 0;
    if (start)
        *start = d->t.start[n];
    if (sectors)
        *sectors = d->t.size[n];
    if (type)
        *type = d->t.type[n];
    return 1;
}

int filsys_disk_set_slice(filsys_disk_t *d, int n, uint64_t start,
                          uint64_t sectors, int type) {
    if (n < 0 || n >= FILSYS_NSLICE || type < 0 || type > UINT16_MAX)
        return -EINVAL;
    d->t.mask |= 1 << n;
    d->t.start[n] = start;
    d->t.size[n] = sectors;
    d->t.type[n] = (uint16_t)type;
    return 0;
}
