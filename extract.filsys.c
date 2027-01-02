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
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <skalibs/genalloc.h>
#include <skalibs/sgetopt.h>

#include "filsys_sandbox.h"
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
    uint64_t       room;     /* the most one file's data can take to read */
};

static const char usage[] =
    "usage: extract.filsys [-v edition] [-o block | -S slice] [-L label] [-P packing] [-c codec]\n"
    "                      [-a arch] [-p] [-V] image directory\n"
    "  -o: the filesystem starts at this 512-byte block of the image\n"
    "  -p: keep the disk's owners (as root), set-id bits and exact modes\n"
    "  -V: name each file as it is extracted\n";

/* A name from the image, with nothing a terminal would act on. */
static void put_name(FILE *f, const char *s) {
    for (; *s; s++)
        if ((unsigned char)*s < 0x20 || *s == 0x7f)
            fprintf(f, "\\%03o", (unsigned char)*s);
        else
            putc(*s, f);
}

static void say(const char *path, const char *what) {
    fputs("extract.filsys: ", stderr);
    put_name(stderr, *path ? path : ".");
    fprintf(stderr, ": %s\n", what);
}

static void fail(struct extract *x, const char *what) {
    say(x->path, what);
    x->errors++;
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
    t[0].tv_nsec = (long)st->atime_nsec;
    t[1].tv_nsec = (long)st->mtime_nsec;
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

/* The file's bytes.  Zeros are not written, so holes stay holes, and what
 * reads as zeros or not at all is asked about, to step over a long hole.  A
 * part that cannot be read is left as zeros and reported.  A block map naming
 * blocks over and over is given up on once it has yielded far more than the
 * volume holds. */
static void copy_data(struct extract *x, int fd, uint32_t ino, uint64_t size) {
    static const uint8_t zero[512];
    uint8_t buf[512];
    int damaged = 0;
    uint64_t off = 0, taken = 0;
    while (off < size) {
        if (taken > x->room) {
            fail(x, "damaged: more data than the volume holds: cut off");
            break;
        }
        size_t want = size - off < sizeof buf ? (size_t)(size - off) : sizeof buf;
        ssize_t r = filsys_read_ino(x->fs, ino, buf, want, (off_t)off);
        taken += want;
        int data = r == (ssize_t)want && memcmp(buf, zero, want);
        if (r != (ssize_t)want)
            damaged = 1;
        else if (data && pwrite(fd, buf, want, (off_t)off) != (ssize_t)want) {
            fail(x, errno ? strerror(errno) : "short write");
            return;
        }
        off += want;
        if (!data && off < size) {
            off_t next = (off_t)off;
            if (filsys_next_data(x->fs, ino, (off_t)off, &next))
                damaged = 1;
            if ((uint64_t)next > off)
                off = (uint64_t)next;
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
    char target[PATH_ROOM] = {0};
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
        put_name(stdout, x->path);
        putchar('\n');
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
        ssize_t n = filsys_readlink_ino(x->fs, ino, target, (PATH_ROOM) - 1);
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
        snprintf(what, sizeof what, "%s device %u,%u: not made",
                 S_ISBLK(st.mode) ? "block" : "character",
                 (unsigned)st.rdev_major, (unsigned)st.rdev_minor);
        say(x->path, what);
        x->devices++;
        return;
    }
    s->path = strdup(x->path);
}

/* One level of the tree, on the heap: the recursion is as deep as the disk is. */
typedef struct {
    filsys_iter_t it;
    char name[NAME_ROOM];
} level_t;

static void walk_level(struct extract *x, uint32_t ino, int fd, int depth,
                       level_t *l) {
    filsys_iter_t *it = &l->it;
    char *name = l->name;
    if (filsys_dir_seek(x->fs, ino, 0, it)) {
        fail(x, "cannot read the directory");
        return;
    }
    size_t len = strlen(x->path);
    uint32_t child;
    const char *raw;
    uint16_t n;
    uint64_t next;
    int rc;
    while ((rc = filsys_dir_next(it, &child, &raw, &n, &next)) == 1) {
        if ((n == 1 && raw[0] == '.') || (n == 2 && raw[0] == '.' && raw[1] == '.'))
            continue;
        if (!n || n >= NAME_ROOM || memchr(raw, '/', n) || memchr(raw, '\0', n)) {
            fail(x, "holds a name that no file can have: skipped");
            continue;
        }
        memcpy(name, raw, n);      /* raw is the iterator's, reused below */
        name[n] = '\0';
        if (len + (len != 0) + n >= sizeof x->path) {
            fail(x, "holds a path too long to make: skipped");
            continue;
        }
        snprintf(x->path + len, sizeof x->path - len, "%s%s", len ? "/" : "", name);
        entry(x, child, fd, name, depth);
        x->path[len] = '\0';
    }
    if (rc < 0)
        fail(x, "cannot read all of the directory");
    filsys_dir_release(it);
}

static void walk(struct extract *x, uint32_t ino, int fd, int depth) {
    level_t *l = calloc(1, sizeof *l);
    if (!l) {
        fail(x, "out of memory");
        return;
    }
    walk_level(x, ino, fd, depth, l);
    free(l);
}

/* The destination: made now (*made is set), or there and empty.  Its
 * descriptor, or -1. */
static int open_destination(const char *dir, int *made) {
    *made = mkdirat(AT_FDCWD, dir, 0777) == 0;
    if (!*made && errno != EEXIST)
        goto bad;
    DIR *d = opendir(dir);
    if (!d)
        goto bad;
    const struct dirent *e;
    while ((e = readdir(d)) != NULL)
        if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..")) {
            closedir(d);
            fprintf(stderr, "extract.filsys: %s is not empty\n", dir);
            return -1;
        }
    closedir(d);
    int fd = openat(AT_FDCWD, dir, O_RDONLY | O_DIRECTORY);
    if (fd >= 0)
        return fd;
bad:
    fprintf(stderr, "extract.filsys: %s: %s\n", dir, strerror(errno));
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
        fprintf(stderr, "extract.filsys: %s: %s\n", image, strerror(errno));
        return NULL;
    }
    if (!off_set) {
        int rc = filsys_label_pick(fd, label, edition, &slice, &why);
        if (rc) {
            fprintf(stderr, "extract.filsys: %s: %s\n", image, why ? why : strerror(-rc));
            close(fd);
            return NULL;
        }
    }
    const char *label_sys = NULL;
    int need_geom = edition == FILSYS_UNIX ||
                    filsys_getformat(edition).detect_geom;
    if (need_geom) {
        if (filsys_identify_disk(&det, image, offset, slice, label, edition,
                                 NULL, &why) != 0) {
            fprintf(stderr, "extract.filsys: cannot determine the filesystem of %s: %s\n",
                    image, why ? why : "no match");
            close(fd);
            return NULL;
        }
        if (edition == FILSYS_UNIX &&
            filsys_refuse_tie(&det, 0, "extract.filsys", image)) {
            close(fd);
            return NULL;
        }
        filsys_tell_alike(&det, "extract.filsys", image, NULL);
        label_sys = filsys_detect_system_name(&det);
        edition = det.edition;
        if (!arch && det.arch)
            arch = det.arch;
        geom.blocksize = det.blocksize;
        geom.freemap = det.freemap;
        geom.byteorder = det.byteorder ? strdup(det.byteorder) : NULL;
        if (det.packing && !packing)
            packing = det.packing;
    }
    close(fd);
    filsys_t *fs = NULL;
    const char *errmsg = NULL;
    int rc = filsys_open_disk_system(&fs, edition, image, 1, offset, getuid(),
                                     getgid(), packing, arch, 0, &geom, 0,
                                     &errmsg, slice, label, label_sys);
    free(geom.byteorder);
    if (rc) {
        fprintf(stderr, "extract.filsys: cannot open %s: %s\n", image,
                errmsg ? errmsg : strerror(-rc));
        return NULL;
    }
    return fs;
}

int main(int argc, char **argv) {
    static struct extract x;
    int edition = FILSYS_UNIX, slice = FILSYS_SLICE_NONE, off_set = 0, c;
    uint64_t offset = 0;
    const char *label = NULL, *packing = NULL, *arch = NULL, *codec = NULL;
    const char *operand[2] = {NULL, NULL};
    int noperand = 0;
    subgetopt l = SUBGETOPT_ZERO;
    char const *const *args = (char const *const *)argv;
    for (;;) {
        c = subgetopt_r(argc, args, ":v:o:S:L:P:c:a:pV", &l);
        if (c == -1) {
            /* after "--" there are only operands */
            int rest = l.ind > 1 && !strcmp(args[l.ind - 1], "--");
            if (l.ind >= argc)
                break;
            do {
                if (noperand < 2)
                    operand[noperand] = args[l.ind];
                noperand++;
                l.ind++;
            } while (rest && l.ind < argc);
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
                fprintf(stderr, "extract.filsys: bad offset '%s'\n", l.arg);
                return 2;
            }
            offset = b * 512;
            off_set = 1;
            break;
        }
        case 'S': {
            long v = strtol(l.arg, &end, 10);
            if (end == l.arg || *end || v < 0 || v >= FILSYS_NSLICE) {
                fprintf(stderr, "extract.filsys: bad slice '%s'\n", l.arg);
                return 2;
            }
            slice = (int)v;
            break;
        }
        case 'L': label = l.arg; break;
        case 'P': packing = l.arg; break;
        case 'c': codec = l.arg; break;
        case 'a': arch = l.arg; break;
        case 'p': x.preserve = 1; break;
        case 'V': x.verbose = 1; break;
        default:
            fprintf(stderr, "%s: %s -- '%c'\n", argv[0],
                    c == ':' ? "option requires an argument" : "invalid option", l.problem);
            fputs(usage, stderr);
            return 2;
        }
    }
    if (noperand != 2) {
        fputs(usage, stderr);
        return 2;
    }
    if ((slice != FILSYS_SLICE_NONE || label) && off_set) {
        fprintf(stderr, "extract.filsys: -S and -L cannot be combined with -o\n");
        return 2;
    }
    /* The destination first: unveil(2) of a directory that is not yet there
     * would not cover what is put into it. */
    int made = 0;
    x.root = open_destination(operand[1], &made);
    if (x.root < 0)
        return 2;
    filsys_sandbox_tree(operand[0], operand[1], !x.preserve);
    x.fs = open_image(operand[0], edition, offset, slice, label, packing, arch, off_set);
    if (x.fs && codec && filsys_choose_codec(x.fs, codec)) {
        fprintf(stderr, "extract.filsys: -c %s: text7, simh32 or raw18, and the PDP-7 only\n",
                codec);
        filsys_close(x.fs);
        x.fs = NULL;
    }
    if (!x.fs) {
        close(x.root);
        if (made)
            rmdir(operand[1]);
        return 2;
    }
    filsys_set_disk_owners(x.fs, x.preserve);
    /* Data and the look past each hole: eight times the volume covers both,
     * even in PDP-7 blocks of 128 bytes. */
    filsys_statfs_t vol;
    x.room = filsys_statfs(x.fs, &vol) ? UINT64_MAX : 8 * vol.blocks * vol.bsize + 65536;
    uint32_t top = filsys_rootino(x.fs);
    struct seen *s = seen_of(&x, top);
    if (s)
        s->dir = 1;
    walk(&x, top, x.root, 0);
    /* The directories' modes and times, each after everything inside it. */
    struct later *later = genalloc_s(struct later, &x.later);
    for (size_t i = 0; i < genalloc_len(struct later, &x.later); i++) {
        snprintf(x.path, sizeof x.path, "%s", later[i].path);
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
    if (x.unowned)
        fprintf(stderr, "extract.filsys: %lu owners could not be set (run as root); "
                "their set-id bits are dropped\n", x.unowned);
    printf("%lu files, %lu directories, %lu hard links, %lu symbolic links",
           x.files, x.dirs, x.links, x.symlinks);
    if (x.devices)
        printf(", %lu devices not made", x.devices);
    if (x.errors)
        printf(", %lu errors", x.errors);
    printf("\n");
    return x.errors ? 1 : 0;
}
