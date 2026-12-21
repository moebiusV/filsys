/* Copyright (C) 2026 David Walther */
/* SPDX-License-Identifier: ISC */
/* extract.filsys.c - copy a whole filesystem out of an image into a
 * directory, with no mount.
 *
 * The image is not trusted.  Nothing is written outside the destination: it
 * must be new or empty, every directory is opened without following a
 * symbolic link, every file is created with O_EXCL, a name holding '/' is
 * refused, a directory is entered once, and no device node is made. */
#include <config.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <skalibs/buffer.h>
#include <skalibs/genalloc.h>
#include <skalibs/sgetopt.h>
#include <skalibs/strerr.h>
#include <skalibs/types.h>

#include "filsys.h"
#include "filsys_ops.h"

enum {
    PATH_ROOM = 4096,        /* the longest path below the destination */
    DEPTH_MAX = 128,         /* directories within directories */
    NAME_ROOM = 256,
    INODE_MAX = 1 << 22      /* far past what any of these formats holds */
};

/* What has been extracted, by inode number. */
struct seen {
    char *path;              /* a file's first name, for later links to it */
    int   dir;               /* a directory already entered */
};

/* A directory's owner, mode and times, set after its contents are in. */
struct later {
    char         *path;
    filsys_stat_t st;
};

struct extract {
    filsys_t      *fs;
    int            root;     /* the destination directory */
    int            preserve; /* -p */
    int            verbose;  /* -V */
    genalloc       seen;     /* struct seen, indexed by inode number */
    genalloc       later;    /* struct later */
    char           path[PATH_ROOM];
    unsigned long  files, dirs, links, symlinks, devices, errors, unowned;
};

static const char usage[] =
    "usage: extract.filsys [-v edition] [-o block | -S slice] [-L label] [-P packing]\n"
    "                      [-a arch] [-p] [-V] image directory\n"
    "  -o: the filesystem starts at this 512-byte block of the image\n"
    "  -p: keep the disk's owners (as root), set-id bits and exact modes\n"
    "  -V: name each file as it is extracted\n";

/* ---- output ----------------------------------------------------------- */

/* As with stdio, a report that cannot be written does not stop the work. */
static void outs(const char *s) {
    (void)buffer_puts(buffer_1, s);
}

static void outu(unsigned long long v) {
    char fmt[UINT64_FMT];
    fmt[uint64_fmt(fmt, v)] = 0;
    outs(fmt);
}

/* A name from the image, with nothing a terminal would act on. */
static void put_name(buffer *b, const char *s) {
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (c < 0x20 || c == 0x7f) {
            char o[4] = {'\\', (char)('0' + (c >> 6)), (char)('0' + ((c >> 3) & 7)),
                         (char)('0' + (c & 7))};
            (void)buffer_put(b, o, 4);
        } else
            (void)buffer_put(b, s, 1);
    }
}

static void say(const char *path, const char *what) {
    (void)buffer_puts(buffer_2, "extract.filsys: ");
    put_name(buffer_2, *path ? path : ".");
    (void)buffer_puts(buffer_2, ": ");
    (void)buffer_puts(buffer_2, what);
    (void)buffer_putflush(buffer_2, "\n", 1);
}

static void fail(struct extract *x, const char *what) {
    say(x->path, what);
    x->errors++;
}

static int usage_error(void) {
    (void)buffer_putsflush(buffer_2, usage);
    return 2;
}

static struct seen *seen_of(struct extract *x, uint32_t ino) {
    if (ino >= INODE_MAX)
        return NULL;
    size_t n = genalloc_len(struct seen, &x->seen);
    if (ino >= n) {
        if (!genalloc_ready(struct seen, &x->seen, (size_t)ino + 1))
            return NULL;
        memset(genalloc_s(struct seen, &x->seen) + n, 0,
               ((size_t)ino + 1 - n) * sizeof(struct seen));
        genalloc_setlen(struct seen, &x->seen, (size_t)ino + 1);
    }
    return genalloc_s(struct seen, &x->seen) + ino;
}

static void times_of(const filsys_stat_t *st, struct timespec t[2]) {
    memset(t, 0, 2 * sizeof *t);
    t[0].tv_sec = (time_t)st->atime;
    t[1].tv_sec = (time_t)st->mtime;
}

/* Owner and mode of the open file or directory fd.  Without -p the owner can
 * always read it and the set-id bits are dropped; they are dropped too when
 * the owner they belong to cannot be set. */
static void set_meta(struct extract *x, int fd, const filsys_stat_t *st, int isdir) {
    mode_t m = (mode_t)(st->mode & 07777);
    if (!x->preserve) {
        m = (m & 0777) | (isdir ? 0700 : 0600);
    } else if (fchown(fd, (uid_t)st->uid, (gid_t)st->gid) != 0) {
        x->unowned++;
        m &= (mode_t)~(S_ISUID | S_ISGID);
    }
    if (fchmod(fd, m) != 0)
        fail(x, strerror(errno));
    struct timespec t[2];
    times_of(st, t);
    if (futimens(fd, t) != 0)
        fail(x, strerror(errno));
}

/* The file's bytes.  Zeros are not written, so holes stay holes; a part that
 * cannot be read is left as zeros and reported. */
static void copy_data(struct extract *x, int fd, uint32_t ino, uint64_t size) {
    static const uint8_t zero[512];
    uint8_t buf[512];
    int damaged = 0;
    for (uint64_t off = 0; off < size; off += sizeof buf) {
        size_t want = size - off < sizeof buf ? (size_t)(size - off) : sizeof buf;
        ssize_t r = filsys_read_ino(x->fs, ino, buf, want, (off_t)off);
        if (r != (ssize_t)want) {
            damaged = 1;
            continue;
        }
        if (memcmp(buf, zero, want) && pwrite(fd, buf, want, (off_t)off) != (ssize_t)want) {
            fail(x, errno ? strerror(errno) : "short write");
            return;
        }
    }
    if (ftruncate(fd, (off_t)size) != 0)
        fail(x, strerror(errno));
    if (damaged)
        fail(x, "damaged: the parts that cannot be read are zeros");
}

static void walk(struct extract *x, uint32_t ino, int fd, int depth);

/* The entry `name` (inode `ino`) of the directory open at fd. */
static void entry(struct extract *x, uint32_t ino, int fd, const char *name, int depth) {
    filsys_inode_t ip;
    filsys_stat_t st;
    if (filsys_read_inode(x->fs, ino, &ip) || filsys_stat_inode(x->fs, &ip, &st)) {
        fail(x, "cannot read its inode");
        return;
    }
    if (ip.mode == 0) {
        fail(x, "names a free inode: skipped");
        return;
    }
    struct seen *s = seen_of(x, ino);
    if (!s) {
        fail(x, "inode number out of range");
        return;
    }
    if (x->verbose) {
        put_name(buffer_1, x->path);
        outs("\n");
    }
    if (S_ISDIR(st.mode)) {
        if (s->dir) {
            fail(x, "a directory with a second name: not entered again");
            return;
        }
        s->dir = 1;
        if (depth >= DEPTH_MAX) {
            fail(x, "directories nested too deep");
            return;
        }
        if (mkdirat(fd, name, 0700) != 0) {
            fail(x, strerror(errno));
            return;
        }
        int sub = openat(fd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
        if (sub < 0) {
            fail(x, strerror(errno));
            return;
        }
        x->dirs++;
        walk(x, ino, sub, depth + 1);
        close(sub);
        struct later l = {.path = strdup(x->path), .st = st};
        if (!l.path || !genalloc_append(struct later, &x->later, &l)) {
            free(l.path);
            fail(x, "out of memory");
        }
        return;
    }
    if (s->path) {
        /* Every part of the old path is a directory or file made here. */
        if (linkat(x->root, s->path, fd, name, 0) != 0)
            fail(x, strerror(errno));
        else
            x->links++;
        return;
    }
    if (S_ISREG(st.mode)) {
        int out = openat(fd, name, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
        if (out < 0) {
            fail(x, strerror(errno));
            return;
        }
        copy_data(x, out, ino, st.size);
        set_meta(x, out, &st, 0);
        if (close(out) != 0)
            fail(x, strerror(errno));
        x->files++;
    } else if (S_ISLNK(st.mode)) {
        char target[PATH_ROOM];
        ssize_t n = filsys_readlink_ino(x->fs, ino, target, sizeof target - 1);
        if (n <= 0) {
            fail(x, "cannot read the link");
            return;
        }
        target[n] = '\0';
        if (symlinkat(target, fd, name) != 0) {
            fail(x, strerror(errno));
            return;
        }
        if (x->preserve &&
            fchownat(fd, name, (uid_t)st.uid, (gid_t)st.gid, AT_SYMLINK_NOFOLLOW) != 0)
            x->unowned++;
        struct timespec t[2];
        times_of(&st, t);
        (void)utimensat(fd, name, t, AT_SYMLINK_NOFOLLOW);
        x->symlinks++;
    } else if (S_ISFIFO(st.mode)) {
        if (mkfifoat(fd, name, 0600) != 0) {
            fail(x, strerror(errno));
            return;
        }
        x->files++;
    } else {
        /* A device node made from an untrusted image would open this
         * machine's devices. */
        char what[64];
        size_t at = S_ISBLK(st.mode) ? sizeof "block device " - 1 : sizeof "character device " - 1;
        memcpy(what, S_ISBLK(st.mode) ? "block device " : "character device ", at);
        at += uint64_fmt(what + at, (st.rdev >> 8) & 0xff);
        what[at++] = ',';
        at += uint64_fmt(what + at, st.rdev & 0xff);
        memcpy(what + at, ": not made", sizeof ": not made");
        say(x->path, what);
        x->devices++;
        return;
    }
    s->path = strdup(x->path);
}

static void walk(struct extract *x, uint32_t ino, int fd, int depth) {
    filsys_iter_t it;
    if (filsys_dir_seek(x->fs, ino, 0, &it)) {
        fail(x, "cannot read the directory");
        return;
    }
    size_t len = strlen(x->path);
    uint32_t child;
    const char *raw;
    uint16_t n;
    uint64_t next;
    int rc;
    while ((rc = filsys_dir_next(&it, &child, &raw, &n, &next)) == 1) {
        if ((n == 1 && raw[0] == '.') || (n == 2 && raw[0] == '.' && raw[1] == '.'))
            continue;
        if (!n || n >= NAME_ROOM || memchr(raw, '/', n) || memchr(raw, '\0', n)) {
            fail(x, "holds a name that no file can have: skipped");
            continue;
        }
        char name[NAME_ROOM];
        memcpy(name, raw, n);      /* raw is the iterator's, reused below */
        name[n] = '\0';
        if (len + (len != 0) + n >= sizeof x->path) {
            fail(x, "holds a path too long to make: skipped");
            continue;
        }
        size_t at = len;
        if (len)
            x->path[at++] = '/';
        memcpy(x->path + at, name, (size_t)n + 1);
        entry(x, child, fd, name, depth);
        x->path[len] = '\0';
    }
    if (rc < 0)
        fail(x, "cannot read all of the directory");
    filsys_dir_release(&it);
}

/* The destination: made now, or there and empty.  Its descriptor, or -1. */
static int open_destination(const char *dir) {
    if (mkdirat(AT_FDCWD, dir, 0777) != 0 && errno != EEXIST)
        goto bad;
    DIR *d = opendir(dir);
    if (!d)
        goto bad;
    const struct dirent *e;
    while ((e = readdir(d)) != NULL)
        if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..")) {
            closedir(d);
            strerr_warn("extract.filsys: ", dir, " is not empty");
            return -1;
        }
    closedir(d);
    int fd = openat(AT_FDCWD, dir, O_RDONLY | O_DIRECTORY);
    if (fd >= 0)
        return fd;
bad:
    strerr_warn("extract.filsys: ", dir, ": ", strerror(errno));
    return -1;
}

/* Open the filesystem of image read-only, finding what was not named. */
static filsys_t *open_image(const char *image, int edition, uint64_t offset, int slice,
                            const char *label, const char *packing, const char *arch,
                            int off_set) {
    filsys_geom_t geom = {0, -1, NULL};
    filsys_detect_t det;
    const char *why = NULL;
    int fd = open(image, O_RDONLY);
    if (fd < 0) {
        strerr_warn("extract.filsys: ", image, ": ", strerror(errno));
        return NULL;
    }
    if (!off_set) {
        int rc = filsys_label_pick(fd, label, edition, &slice, &why);
        if (rc) {
            strerr_warn("extract.filsys: ", image, ": ", why ? why : strerror(-rc));
            close(fd);
            return NULL;
        }
    }
    if (edition == FILSYS_UNIX || edition == FILSYS_V10) {
        uint64_t size = 0;
        if (filsys_dev_size(fd, &size) != 0 ||
            filsys_detect_slice(&det, fd, offset, size, slice, label, edition, &why) != 0) {
            strerr_warn("extract.filsys: cannot determine the filesystem of ", image,
                        ": ", why ? why : "no match");
            close(fd);
            return NULL;
        }
        edition = det.edition;
        geom.blocksize = det.blocksize;
        geom.freemap = det.freemap;
        geom.byteorder = det.byteorder ? strdup(det.byteorder) : NULL;
        if (det.packing && !packing)
            packing = det.packing;
    }
    close(fd);
    filsys_t *fs = NULL;
    const char *errmsg = NULL;
    int rc = filsys_open_disk(&fs, edition, image, 1, offset, getuid(), getgid(), packing,
                              arch, 0, &geom, 0, &errmsg, slice, label);
    free(geom.byteorder);
    if (rc) {
        strerr_warn("extract.filsys: cannot open ", image, ": ",
                    errmsg ? errmsg : strerror(-rc));
        return NULL;
    }
    return fs;
}

int main(int argc, char **argv) {
    static struct extract x;
    int edition = FILSYS_UNIX, slice = FILSYS_SLICE_NONE, off_set = 0, c;
    uint64_t offset = 0;
    const char *label = NULL, *packing = NULL, *arch = NULL;
    subgetopt l = SUBGETOPT_ZERO;
    char const *const *args = (char const *const *)argv;
    const char *operand[2] = {NULL, NULL};
    int noperand = 0;
    for (;;) {
        c = subgetopt_r(argc, args, ":v:o:S:L:P:a:pV", &l);
        if (c == -1) {
            /* operands may come before options, as with getopt(3) of the GNU
             * C library; after "--" there are only operands */
            int only = l.ind > 1 && !strcmp(args[l.ind - 1], "--");
            if (l.ind >= argc)
                break;
            do {
                if (noperand < 2)
                    operand[noperand] = args[l.ind];
                noperand++;
                l.ind++;
            } while (only && l.ind < argc);
            if (l.ind >= argc)
                break;
            continue;
        }
        char *end = NULL;
        switch (c) {
        case 'v':
            edition = filsys_parse_edition("extract.filsys", l.arg);
            if (edition < 0)
                return 2;
            break;
        case 'o': {
            errno = 0;
            unsigned long long b = *l.arg >= '0' && *l.arg <= '9'
                                   ? strtoull(l.arg, &end, 0) : 0;
            if (!end || *end || errno || b > (unsigned long long)INT64_MAX / 512) {
                strerr_warn("extract.filsys: bad offset '", l.arg, "'");
                return 2;
            }
            offset = b * 512;
            off_set = 1;
            break;
        }
        case 'S': {
            long v = strtol(l.arg, &end, 10);
            if (end == l.arg || *end || v < 0 || v >= FILSYS_NSLICE) {
                strerr_warn("extract.filsys: bad slice '", l.arg, "'");
                return 2;
            }
            slice = (int)v;
            break;
        }
        case 'L': label = l.arg; break;
        case 'P': packing = l.arg; break;
        case 'a': arch = l.arg; break;
        case 'p': x.preserve = 1; break;
        case 'V': x.verbose = 1; break;
        default: {
            char opt[2] = {(char)l.problem, 0};
            strerr_warn(argv[0], c == ':' ? ": option requires an argument -- '"
                                          : ": invalid option -- '", opt, "'");
            return usage_error();
        }
        }
    }
    if (noperand != 2)
        return usage_error();
    if ((slice != FILSYS_SLICE_NONE || label) && off_set) {
        strerr_warn("extract.filsys: -S and -L cannot be combined with -o");
        return 2;
    }
    x.fs = open_image(operand[0], edition, offset, slice, label, packing, arch, off_set);
    if (!x.fs)
        return 2;
    filsys_set_disk_owners(x.fs, x.preserve);
    x.root = open_destination(operand[1]);
    if (x.root < 0) {
        filsys_close(x.fs);
        return 2;
    }
    uint32_t top = filsys_rootino(x.fs);
    struct seen *s = seen_of(&x, top);
    if (s)
        s->dir = 1;
    walk(&x, top, x.root, 0);
    /* The directories' modes and times, each after everything inside it. */
    struct later *later = genalloc_s(struct later, &x.later);
    for (size_t i = 0; i < genalloc_len(struct later, &x.later); i++) {
        memcpy(x.path, later[i].path, strlen(later[i].path) + 1);
        int fd = openat(x.root, x.path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
        if (fd < 0)
            fail(&x, strerror(errno));
        else {
            set_meta(&x, fd, &later[i].st, 1);
            close(fd);
        }
        free(later[i].path);
    }
    x.path[0] = '\0';
    filsys_inode_t ip;
    filsys_stat_t st;
    if (x.preserve && !filsys_read_inode(x.fs, top, &ip) && !filsys_stat_inode(x.fs, &ip, &st))
        set_meta(&x, x.root, &st, 1);
    for (size_t i = 0; i < genalloc_len(struct seen, &x.seen); i++)
        free(genalloc_s(struct seen, &x.seen)[i].path);
    genalloc_free(struct seen, &x.seen);
    genalloc_free(struct later, &x.later);
    close(x.root);
    filsys_close(x.fs);
    if (x.unowned) {
        char fmt[UINT64_FMT];
        fmt[uint64_fmt(fmt, x.unowned)] = 0;
        strerr_warn("extract.filsys: ", fmt, " owners could not be set (run as root); "
                    "their set-id bits are dropped");
    }
    outu(x.files);
    outs(" files, ");
    outu(x.dirs);
    outs(" directories, ");
    outu(x.links);
    outs(" hard links, ");
    outu(x.symlinks);
    outs(" symbolic links");
    if (x.devices) {
        outs(", ");
        outu(x.devices);
        outs(" devices not made");
    }
    if (x.errors) {
        outs(", ");
        outu(x.errors);
        outs(" errors");
    }
    outs("\n");
    (void)buffer_flush(buffer_1);
    return x.errors ? 1 : 0;
}
