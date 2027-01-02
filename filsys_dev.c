/* Copyright (C) 2026 David Walther */
/* SPDX-License-Identifier: ISC */
/* filsys_dev.c - the disk under an image: its size, its sector size, and
 * positional I/O that a raw disk device accepts.
 *
 * A regular file is any size and takes I/O at any byte.  A Linux block
 * device reports its size by lseek and buffers I/O at any byte too.  The
 * raw disks of the BSDs, macOS and illumos (character devices) report no
 * size by lseek and refuse I/O that is not whole sectors at a sector
 * boundary (EINVAL); their size and sector size come from each system's
 * own ioctl, and filsys_pread/filsys_pwrite go through whole sectors when
 * the direct call is refused.  The system tests below are the only
 * conditional code; each names its source header.
 */
#include <config.h>
#include "filsys.h"
#include "filsys_ops.h"
#include "v7fs.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

#if defined(__linux__)
#include <sys/mount.h>           /* BLKGETSIZE64, BLKSSZGET (glibc and musl alike) */
#elif defined(__FreeBSD__) || defined(__MidnightBSD__)
#include <sys/disk.h>            /* DIOCGMEDIASIZE, DIOCGSECTORSIZE */
#elif defined(__DragonFly__)
#include <sys/diskslice.h>       /* DIOCGPART: struct partinfo */
#elif defined(__NetBSD__)
#include <sys/dkio.h>            /* DIOCGMEDIASIZE, DIOCGSECTORSIZE */
#elif defined(__OpenBSD__)
#include <sys/disklabel.h>       /* DIOCGDINFO, DL_GETPSIZE, DISKPART */
#include <sys/dkio.h>
#elif defined(__APPLE__)
#include <sys/disk.h>            /* DKIOCGETBLOCKCOUNT, DKIOCGETBLOCKSIZE */
#elif defined(__sun)
#include <sys/dkio.h>            /* DKIOCGMEDIAINFO: struct dk_minfo */
#endif

/* The system's own answer for a device: 0 with *size (bytes) and *sect, or
 * -1 when it has none (a regular file, or an ioctl the device refuses). */
static int dev_query(int fd, uint64_t *size, uint32_t *sect) {
#if defined(__linux__)
    uint64_t b = 0;
    int s = 0;
    if (ioctl(fd, BLKGETSIZE64, &b) || ioctl(fd, BLKSSZGET, &s) || s <= 0)
        return -1;
    *size = b;
    *sect = (uint32_t)s;
    return 0;
#elif defined(__FreeBSD__) || defined(__MidnightBSD__) || defined(__NetBSD__)
    off_t b = 0;
    u_int s = 0;
    if (ioctl(fd, DIOCGMEDIASIZE, &b) || ioctl(fd, DIOCGSECTORSIZE, &s) || !s)
        return -1;
    *size = (uint64_t)b;
    *sect = s;
    return 0;
#elif defined(__DragonFly__)
    struct partinfo p;
    if (ioctl(fd, DIOCGPART, &p) || !p.media_blksize)
        return -1;
    *size = (uint64_t)p.media_size;
    *sect = p.media_blksize;
    return 0;
#elif defined(__OpenBSD__)
    struct disklabel dl;
    struct stat st;
    if (fstat(fd, &st) || ioctl(fd, DIOCGDINFO, &dl) || !dl.d_secsize)
        return -1;
    *size = (uint64_t)DL_GETPSIZE(&dl.d_partitions[DISKPART(st.st_rdev)]) * dl.d_secsize;
    *sect = dl.d_secsize;
    return 0;
#elif defined(__APPLE__)
    uint64_t n = 0;
    uint32_t s = 0;
    if (ioctl(fd, DKIOCGETBLOCKCOUNT, &n) || ioctl(fd, DKIOCGETBLOCKSIZE, &s) || !s)
        return -1;
    *size = n * s;
    *sect = s;
    return 0;
#elif defined(__sun)
    struct dk_minfo m;
    if (ioctl(fd, DKIOCGMEDIAINFO, &m) || !m.dki_lbsize)
        return -1;
    *size = (uint64_t)m.dki_capacity * m.dki_lbsize;
    *sect = m.dki_lbsize;
    return 0;
#elif defined(_WIN32)
    return filsys_win_disk(fd, size, sect);
#else
    (void)fd;
    (void)size;
    (void)sect;
    return -1;
#endif
}

int filsys_dev_size(int fd, uint64_t *sz) {
    struct stat st;
    uint32_t s;
    if (fstat(fd, &st) != 0)
        return -1;
    if (S_ISREG(st.st_mode)) {
        *sz = (uint64_t)st.st_size;
        return 0;
    }
    if ((S_ISBLK(st.st_mode) || S_ISCHR(st.st_mode)) && dev_query(fd, sz, &s) == 0)
        return 0;
    off_t end = lseek(fd, 0, SEEK_END);
    if (end < 0)
        return -1;
    *sz = (uint64_t)end;
    return 0;
}

int filsys_dev_sector(int fd, uint32_t *sect) {
    struct stat st;
    uint64_t size;
    *sect = 512;
    if (fstat(fd, &st) != 0)
        return -1;
    if (!S_ISBLK(st.st_mode) && !S_ISCHR(st.st_mode))
        return 0;
    return dev_query(fd, &size, sect) == 0 ? 0 : -1;
}

/* Through whole sectors of `ss` bytes: a bounce of BOUNCE bytes at a time,
 * read whole, patched and written back whole for a write.  Returns the bytes
 * done (short only at the end of the device for a read), or -1 with errno. */
enum { BOUNCE = 16384 };

static ssize_t pread_through(int fd, void *buf, size_t n, uint64_t off, uint32_t ss,
                              uint8_t *b) {
    size_t done = 0;
    if (!ss || ss > BOUNCE || BOUNCE % ss) {
        errno = EINVAL;
        return -1;
    }
    while (done < n) {
        uint64_t at = off + done;
        uint64_t start = at / ss * ss;
        size_t skip = (size_t)(at - start);
        size_t want = skip + (n - done);
        size_t len = want > BOUNCE ? BOUNCE : (want + ss - 1) / ss * ss;
        ssize_t r = pread(fd, b, len, (off_t)start);
        if (r < 0)
            return done ? (ssize_t)done : -1;
        if ((size_t)r <= skip)
            break;                      /* the end of the device */
        size_t got = (size_t)r - skip;
        if (got > n - done)
            got = n - done;
        memcpy((uint8_t *)buf + done, b + skip, got);
        done += got;
        if ((size_t)r < len)
            break;
    }
    return (ssize_t)done;
}

static ssize_t pwrite_through(int fd, const void *buf, size_t n, uint64_t off, uint32_t ss,
                              uint8_t *b) {
    size_t done = 0;
    if (!ss || ss > BOUNCE || BOUNCE % ss) {
        errno = EINVAL;
        return -1;
    }
    while (done < n) {
        uint64_t at = off + done;
        uint64_t start = at / ss * ss;
        size_t skip = (size_t)(at - start);
        size_t want = skip + (n - done);
        size_t len = want > BOUNCE ? BOUNCE : (want + ss - 1) / ss * ss;
        size_t put = len - skip < n - done ? len - skip : n - done;
        /* The sectors the write covers only in part are read first. */
        if (skip || put < len - skip) {
            ssize_t r = pread(fd, b, len, (off_t)start);
            if (r < 0)
                return done ? (ssize_t)done : -1;
            if ((size_t)r < len)
                memset(b + r, 0, len - (size_t)r);
        }
        memcpy(b + skip, (const uint8_t *)buf + done, put);
        ssize_t w = pwrite(fd, b, len, (off_t)start);
        if (w != (ssize_t)len)
            return done ? (ssize_t)done : -1;
        done += put;
    }
    return (ssize_t)done;
}

ssize_t filsys_pread_sect(int fd, void *buf, size_t n, uint64_t off, uint32_t ss) {
    uint8_t *b = malloc(BOUNCE);
    if (!b)
        return -1;
    ssize_t r = pread_through(fd, buf, n, off, ss, b);
    int e = errno;
    free(b);
    errno = e;
    return r;
}

ssize_t filsys_pwrite_sect(int fd, const void *buf, size_t n, uint64_t off, uint32_t ss) {
    uint8_t *b = malloc(BOUNCE);
    if (!b)
        return -1;
    ssize_t r = pwrite_through(fd, buf, n, off, ss, b);
    int e = errno;
    free(b);
    errno = e;
    return r;
}

/* The direct call first: it is all a file or a Linux block device needs.
 * Refused (EINVAL, which pread gives a raw disk for a part of a sector),
 * the same I/O again through whole sectors. */
ssize_t filsys_pread(int fd, void *buf, size_t n, uint64_t off) {
    ssize_t r = pread(fd, buf, n, (off_t)off);
    uint32_t ss;
    if (r >= 0 || errno != EINVAL || filsys_dev_sector(fd, &ss))
        return r;
    return filsys_pread_sect(fd, buf, n, off, ss);
}

ssize_t filsys_pwrite(int fd, const void *buf, size_t n, uint64_t off) {
    ssize_t r = pwrite(fd, buf, n, (off_t)off);
    uint32_t ss;
    if (r >= 0 || errno != EINVAL || filsys_dev_sector(fd, &ss))
        return r;
    return filsys_pwrite_sect(fd, buf, n, off, ss);
}

/* ---- the engine's image files (filsys_common.h) ------------------------- */

/* The default transport: positional read/write on the open image.  Every block
 * access routes through fs->io so a test can swap in a fault-injecting
 * implementation without touching the format code. */
static int io_file_read(filsys_edition_t *fs, void *buf, size_t n, off_t off) {
    ssize_t r = filsys_pread(fs->fd, buf, n, (uint64_t)off);
    if (r == (ssize_t)n)
        return 0;
    /* Past the end of a file that stops short of its filesystem (see
     * filsys_fits_image): the blocks the simulator never wrote are zeros.
     * filsys_check_range has already kept off within the filesystem. */
    if (r >= 0) {
        memset((uint8_t *)buf + r, 0, n - (size_t)r);
        return 0;
    }
    return -EIO;
}
static int io_file_write(filsys_edition_t *fs, const void *buf, size_t n, off_t off) {
    ssize_t r = filsys_pwrite(fs->fd, buf, n, (uint64_t)off);
    return r == (ssize_t)n ? 0 : -EIO;
}
const filsys_io_t filsys_io_file = { io_file_read, io_file_write, NULL, NULL };

int filsys_detect_io(filsys_detect_t *out, filsys_edition_t *via, int fd,
                     uint64_t offset, uint64_t size, int filter,
                     const char **why)
{
    if (via && via->io)
        return filsys_detect_via(out, via->io, via->fd, via->io_state,
                                 via->imgsize, 0, size, filter, why);
    return filsys_detect_via(out, &filsys_io_file, fd, via ? via->io_state : NULL,
                             via ? via->imgsize : 0, offset, size, filter, why);
}

int filsys_detect(filsys_detect_t *out, int fd, uint64_t offset, uint64_t size,
                  int filter, const char **why)
{
    return filsys_detect_io(out, NULL, fd, offset, size, filter, why);
}

void filsys_host_report(void *arg, const char *text) {
    (void)arg;
    fputs(text, stdout);
}

int filsys_host_attach(filsys_edition_t *fs, const char *path, int readonly) {
    fs->fd = open(path, readonly ? O_RDONLY : O_RDWR);
    if (fs->fd < 0)
        return -errno;
    fs->io = &filsys_io_file;
    return 0;
}

void filsys_host_detach(filsys_edition_t *fs) {
    if (fs->fd >= 0)
        close(fs->fd);
    fs->fd = -1;
}

/* The V8 family's block size, free-space form and byte order are not implied
 * by the edition.  Fill those the caller left unset from what was found on the
 * volume, unless a field the caller did give contradicts it: then what was
 * found describes something else, and the edition's defaults stand. */
void filsys_geom_fill(filsys_geom_t *g, const filsys_geom_t *found) {
    if ((g->blocksize && found->blocksize && g->blocksize != found->blocksize) ||
        (g->freemap >= 0 && found->freemap >= 0 && g->freemap != found->freemap) ||
        (g->byteorder && found->byteorder && strcmp(g->byteorder, found->byteorder)))
        return;
    if (!g->blocksize)
        g->blocksize = found->blocksize;
    if (g->freemap < 0)
        g->freemap = found->freemap;
    if (!g->byteorder)
        g->byteorder = found->byteorder;
}

void filsys_host_probe_geom(filsys_geom_t *g, int edition, const char *path,
                            uint64_t offset, int slice, const char *label) {
    if (g->blocksize && g->freemap >= 0 && g->byteorder)
        return;
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return;                 /* the open proper reports it */
    uint64_t size = 0;
    filsys_detect_t det;
    const char *why = NULL;
    if (filsys_dev_size(fd, &size) == 0 &&
        filsys_detect_slice(&det, fd, offset, size, slice, label, edition, &why) == 0 &&
        det.edition == edition &&
        !filsys_survey_as(&det, path, offset, slice, label, edition)) {
        filsys_geom_t found = { det.blocksize, det.freemap, (char *)det.byteorder };
        filsys_geom_fill(g, &found);
    }
    close(fd);
}

int filsys_host_read_at(const char *path, void *buf, size_t n, uint64_t off,
                        const char **why) {
    *why = NULL;
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        int e = errno;
        *why = strerror(e);
        return -e;
    }
    ssize_t r = filsys_pread(fd, buf, n, off);
    close(fd);
    return r == (ssize_t)n ? 0 : -EIO;
}

/* The lock itself (lock_image in filsys.c says what it is for). */
int filsys_host_lock(int fd, int readonly, uint64_t start, uint64_t len,
                     const char *path) {
    struct flock lk = { .l_type = F_WRLCK, .l_whence = SEEK_SET,
                        .l_start = (off_t)start, .l_len = (off_t)len };
    /* OFD locks are a Linux-only feature (per-open-file-description); POSIX
     * record locks (the BSDs/macOS/illumos) are per-process and drop on any
     * close of the file -- the best those hosts offer.  Solaris/illumos declare
     * F_OFD_SETLK for Linux binary compatibility but its kernel rejects it with
     * EINVAL, so the OFD path is gated on __linux__. */
#if defined(__linux__) && defined(F_OFD_SETLK)
    int setlk = F_OFD_SETLK, getlk = F_OFD_GETLK;
#else
    int setlk = F_SETLK, getlk = F_GETLK;
#endif
    if (readonly) {
        if (fcntl(fd, getlk, &lk) == 0 && lk.l_type == F_WRLCK)
            fprintf(stderr, "filsys: warning: %s is open read-write elsewhere; "
                    "this mount won't see those writes\n", path);
        return 0;
    }
    if (fcntl(fd, setlk, &lk) == 0)
        return 0;
    fprintf(stderr, "filsys: %s is already open read-write (lock: %s; "
            "use -o no_lock to override)\n", path, strerror(errno));
    return -EBUSY;
}

int filsys_host_fsync(int fd) {
    return fsync(fd) == 0 ? 0 : -errno;
}

/* The tools' "-v NAME": filsys_edition_by_name with a message on stderr.  Here,
 * with the other host code, so that filsys_names.c needs no stdio and a kernel
 * can compile it (MANIFEST.kernel). */
int filsys_parse_edition(const char *tool, const char *name) {
    int e = filsys_edition_by_name(name);
    if (e < 0)
        fprintf(stderr, "%s: bad edition '%s'\n", tool, name);
    return e;
}
