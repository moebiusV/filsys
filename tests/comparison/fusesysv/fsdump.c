/* fsdump.c - dump a filesystem tree through libfilsys, without FUSE.
 *
 * Prints the same tab-separated lines as treedump.py (path, type, mode, size,
 * nlink, uid, gid, rdev major,minor, mtime, symlink target or SHA-256,
 * ino=N), but with the on-disk uid and gid rather than the mounting user,
 * and with no kernel permission checks, so mode-0000 directories and
 * execute-only files are read too.  Used to compare against a FUSE-sysv
 * mount, which reports on-disk owners and does not check permissions.
 *
 * Build (from a built filsys tree F):
 *   cc -std=c17 -O2 -I$F -o fsdump fsdump.c $F/libfilsys.a -lcrypto
 * Run:
 *   ./fsdump IMAGE [SLICE]      # SLICE: label slice, default: the one found
 *   ./fsdump IMAGE flat         # a raw filesystem image, no label
 *   (sort the output: the order here is the walk order)
 */
#define _POSIX_C_SOURCE 200809L
#include "filsys_ops.h"

#include <errno.h>
#include <limits.h>
#include <fcntl.h>
#include <openssl/evp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static filsys_t *fs;

static const char *kind(uint32_t m) {
    switch (m & S_IFMT) {
    case S_IFREG: return "f";
    case S_IFDIR: return "d";
    case S_IFLNK: return "l";
    case S_IFCHR: return "c";
    case S_IFBLK: return "b";
    case S_IFIFO: return "p";
    case S_IFSOCK: return "s";
    }
    return "?";
}

static void sha(uint32_t ino, uint64_t size, char out[65]) {
    EVP_MD_CTX *c = EVP_MD_CTX_new();
    EVP_DigestInit_ex(c, EVP_sha256(), NULL);
    static unsigned char buf[1 << 16];
    uint64_t off = 0;
    while (off < size) {
        size_t want = size - off > sizeof buf ? sizeof buf : (size_t)(size - off);
        ssize_t n = filsys_read_ino(fs, ino, buf, want, (off_t)off);
        if (n <= 0) {
            snprintf(out, 65, "ERR:%s", n < 0 ? strerror((int)-n) : "short");
            EVP_MD_CTX_free(c);
            return;
        }
        EVP_DigestUpdate(c, buf, (size_t)n);
        off += (uint64_t)n;
    }
    unsigned char d[32];
    unsigned dl = 0;
    EVP_DigestFinal_ex(c, d, &dl);
    EVP_MD_CTX_free(c);
    for (int i = 0; i < 32; i++)
        snprintf(out + 2 * i, 3, "%02x", d[i]);
}

static void dump(uint32_t ino, const char *rel, int depth) {
    filsys_inode_t ip;
    filsys_stat_t st;
    if (filsys_read_inode(fs, ino, &ip) || filsys_stat_inode(fs, &ip, &st)) {
        printf("%s\tERR:inode %u\n", rel, ino);
        return;
    }
    const char *k = kind(st.mode);
    char rdev[32] = "-";
    if (*k == 'c' || *k == 'b')
        snprintf(rdev, sizeof rdev, "%u,%u", st.rdev >> 8, st.rdev & 0xff);
    char tail[1100] = "-";
    if (*k == 'l') {
        ssize_t n = filsys_readlink_ino(fs, ino, tail, sizeof tail - 1);
        if (n < 0)
            snprintf(tail, sizeof tail, "ERR:%s", strerror((int)-n));
        else
            tail[n] = 0;
    } else if (*k == 'f') {
        sha(ino, st.size, tail);
    }
    printf("%s\t%s\t%04o\t%llu\t%u\t%d\t%d\t%s\t%llu\t%s\tino=%u\n", rel, k,
           st.mode & 07777, (unsigned long long)st.size, st.nlink,
           (int)(uint16_t)ip.uid, (int)(uint16_t)ip.gid, rdev,
           (unsigned long long)st.mtime, tail, ino);
    if (*k != 'd' || depth > 64)
        return;
    filsys_iter_t it;
    if (filsys_dir_seek(fs, ino, 0, &it)) {
        printf("%s\tWALKERR\n", rel);
        return;
    }
    uint32_t cino;
    const char *name;
    uint16_t nl;
    uint64_t next;
    int r;
    /* Collect first: the iterator's buffer is reused. */
    size_t cap = 64, n = 0;
    struct ent { uint32_t ino; char name[256]; } *v = malloc(cap * sizeof *v);
    while ((r = filsys_dir_next(&it, &cino, &name, &nl, &next)) == 1) {
        if ((nl == 1 && name[0] == '.') || (nl == 2 && name[0] == '.' && name[1] == '.'))
            continue;
        if (n == cap)
            v = realloc(v, (cap *= 2) * sizeof *v);
        v[n].ino = cino;
        memcpy(v[n].name, name, nl);
        v[n].name[nl] = 0;
        n++;
    }
    filsys_dir_release(&it);
    if (r < 0)
        printf("%s\tWALKERR:%s\n", rel, strerror(-r));
    for (size_t i = 0; i < n; i++) {
        size_t len = strlen(rel) + strlen(v[i].name) + 2;
        char *p = malloc(len);
        int top = !strcmp(rel, ".");
        snprintf(p, len, "%s%s%s", top ? "" : rel, top ? "" : "/", v[i].name);
        dump(v[i].ino, p, depth + 1);
        free(p);
    }
    free(v);
}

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
    if (argc < 2) {
        fprintf(stderr, "usage: fsdump IMAGE [SLICE|flat]\n");
        return 2;
    }
    int slice = FILSYS_SLICE_NONE;
    const char *why = NULL;
    int fd = open(argv[1], O_RDONLY);
    if (fd < 0) { perror(argv[1]); return 1; }
    if (argc > 2 && strcmp(argv[2], "flat"))
        slice = (int)num(argv[2]);
    else if (argc <= 2 && filsys_label_pick(fd, FILSYS_UNIX, &slice, &why)) {
        fprintf(stderr, "label: %s\n", why ? why : "?");
        return 1;
    }
    uint64_t sz = 0;
    filsys_dev_size(fd, &sz);
    filsys_detect_t det;
    if (filsys_detect_slice(&det, fd, 0, sz, slice, FILSYS_UNIX, &why)) {
        fprintf(stderr, "detect: %s\n", why ? why : "?");
        return 1;
    }
    close(fd);
    filsys_geom_t g = { det.blocksize, det.freemap,
                        det.byteorder ? strdup(det.byteorder) : NULL };
    const char *em = NULL;
    int rc = filsys_open_disk(&fs, det.edition, argv[1], 1, 0, 0, 0, det.packing,
                              NULL, 0, &g, 1, &em, slice);
    if (rc) {
        fprintf(stderr, "open: %s\n", em ? em : strerror(-rc));
        return 1;
    }
    dump(filsys_rootino(fs), ".", 0);
    filsys_close(fs);
    return 0;
}
