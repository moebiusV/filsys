/* slicecopy.c - copy one slice of a labelled disk out to a raw image, or
 * back in, through filsys's label code (unixpc.c: spare sectors skipped,
 * bad blocks remapped).  The raw image is what FUSE-sysv calls an "FS image"
 * and what s4export makes.
 *
 * Build (from a built filsys tree F):
 *   cc -std=c17 -O2 -I$F -o slicecopy slicecopy.c $F/libfilsys.a
 * Run:
 *   ./slicecopy out DISK SLICE RAW    # slice -> raw file
 *   ./slicecopy in  DISK SLICE RAW    # raw file -> slice (DISK is written)
 *   ./slicecopy info DISK SLICE       # print the slice's logical length
 */
#define _POSIX_C_SOURCE 200809L
#include <config.h>
#include "filsys.h"
#include "filsys_ops.h"

#include <errno.h>
#include <limits.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* A command-line number: all digits, in range, or the program stops. */
static long num(const char *s) {
    char *end;
    errno = 0;
    long v = strtol(s, &end, 10);
    if (errno || end == s || *end || v < 0 || v > INT_MAX) {
        fprintf(stderr, "not a number: %s\n", s);
        exit(2);
    }
    return v;
}

int main(int argc, char **argv) {
    if (argc < 4) {
        fprintf(stderr, "usage: slicecopy out|in|info DISK SLICE [RAW]\n");
        return 2;
    }
    int in = !strcmp(argv[1], "in");
    int info = !strcmp(argv[1], "info");
    filsys_edition_t ed = {0};
    ed.fd = open(argv[2], in ? O_RDWR : O_RDONLY);
    if (ed.fd < 0) { perror(argv[2]); return 1; }
    ed.io = &filsys_io_file;
    const char *why = NULL;
    int rc = filsys_label_bind(&ed, (int)num(argv[3]), &why);
    if (rc) {
        fprintf(stderr, "bind: %s (%s)\n", why ? why : "?", strerror(-rc));
        return 1;
    }
    uint64_t n = ed.imgsize;
    if (info) {
        printf("%llu bytes, %llu KiB blocks\n", (unsigned long long)n,
               (unsigned long long)(n / 1024));
        return 0;
    }
    int rfd = in ? open(argv[4], O_RDONLY)
                 : open(argv[4], O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (rfd < 0) { perror(argv[4]); return 1; }
    static unsigned char buf[1 << 16];
    for (uint64_t off = 0; off < n;) {
        size_t c = n - off > sizeof buf ? sizeof buf : (size_t)(n - off);
        if (in) {
            if (pread(rfd, buf, c, (off_t)off) != (ssize_t)c) { perror("read raw"); return 1; }
            rc = ed.io->write(&ed, buf, c, (off_t)off);
        } else {
            rc = ed.io->read(&ed, buf, c, (off_t)off);
            if (!rc && pwrite(rfd, buf, c, (off_t)off) != (ssize_t)c) { perror("write raw"); return 1; }
        }
        if (rc) {
            fprintf(stderr, "slice %s at %llu: %s\n", in ? "write" : "read",
                    (unsigned long long)off, strerror(-rc));
            return 1;
        }
        off += c;
    }
    close(rfd);
    filsys_io_release(&ed);
    close(ed.fd);
    return 0;
}
