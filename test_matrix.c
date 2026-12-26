/* test_matrix.c - the regression suite: exercise every backend through the
 * library at the sizes and boundaries that have actually shipped bugs, then
 * run fsck and require a clean filesystem.
 *
 * Per format the suite writes and reads back a set of sizes that straddle the
 * direct-block / indirect-block promotion boundary (`direct`) and the odd-byte
 * packing cases (a half-full trailing word), checks the reported size matches,
 * rejects the one-byte-past-the-ceiling write, cycles truncate down/up/zero and
 * requires fsck to report errors=0 missing=0 dup=0 afterward.
 *
 * This is the matrix the earlier releases lacked; it would have caught the
 * PDP-7 large-file break, the odd-byte size bug, the truncate/delete block
 * leak, and the allocator zeroing leak before they shipped.
 *
 * SPDX-License-Identifier: ISC
 */
#include <config.h>
#include "filsys.h"
#include "v7fs.h"
#include "filsys_ops.h"
#include "ffs.h"
#include "pdp7fs.h"
#include "unixpc.h"
#include "unixpc_iv.h"
#include "instrument.h"
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <setjmp.h>
#include <sys/wait.h>

static int failures;

static void ok(const char *what, int cond) {
    printf("%s %s\n", cond ? "ok  " : "FAIL", what);
    if (!cond)
        failures++;
}

/* A test this platform or edition cannot support is not run, and says so. */
static void skip(const char *what, const char *why) {
    printf("skip %s: %s\n", what, why);
}
static void skip_for(const char *edition, const char *what, const char *why) {
    printf("skip %s %s: %s\n", edition, what, why);
}

/* Create a fresh filesystem image through the library (filsys_mkfs), replacing
 * the old shell-out to ./mkfs.filsys.  `blocks` is the volume size (0 = PDP-7's
 * fixed RB09 geometry); `geom` is an optional V8-family geometry override.
 * Returns 0 on success, -1 on failure (including a mkfs that rejects its
 * arguments).  The image is created (or truncated) to the final written size. */
static int mkfs_image(int edition, const char *img, int blocks,
                      const filsys_geom_t *geom) {
    filsys_desc_t desc = filsys_getformat(edition);
    int fd = open(img, O_RDWR | O_CREAT | O_TRUNC, 0666);
    if (fd < 0)
        return -1;

    uint64_t size = (edition == FILSYS_PDP7)
        ? (uint64_t)P7_NBLOCKS * desc.word->block_bytes
        : (uint64_t)blocks * desc.bsize;
    if (ftruncate(fd, (off_t)size) < 0) {
        close(fd);
        return -1;
    }

    filsys_mkfs_opts_t opts = {0};
    opts.blocks = blocks;
    opts.geom = geom;
    /* UFS: the block size the matrix counts in, whatever newfs would take */
    if (edition == FILSYS_UFS1 || edition == FILSYS_UFS2)
        opts.bsize = edition == FILSYS_UFS1 ? 16384 : 32768;
    uint64_t written = 0;
    const char *err = NULL;
    int rc = filsys_mkfs(edition, &filsys_io_file, fd, 0, &opts, &written, &err);
    if (written)
        rc |= ftruncate(fd, (off_t)written) < 0;
    close(fd);
    return rc;
}

/* Run a program with no shell between: argv as it stands, its stdout and
 * stderr into `out` (cut to n-1 bytes).  Returns the exit status, or -1. */
static int run_argv(const char *const argv[], char *out, size_t n) {
    int fd[2];
    out[0] = '\0';
    if (pipe(fd))
        return -1;
    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0) {
        dup2(fd[1], 1);
        dup2(fd[1], 2);
        close(fd[0]);
        close(fd[1]);
        execvp(argv[0], (char *const *)argv);
        _exit(127);
    }
    close(fd[1]);
    size_t got = 0;
    char spill[512];
    ssize_t r;
    do {    /* read to the end, so that the program is never cut off */
        size_t room = n - 1 - got;
        r = read(fd[0], room ? out + got : spill, room ? room : sizeof spill);
        if (r > 0 && room)
            got += (size_t)r;
    } while (r > 0 || (r < 0 && errno == EINTR));
    out[got] = '\0';
    close(fd[0]);
    int st;
    if (pid < 0 || waitpid(pid, &st, 0) != pid || !WIFEXITED(st))
        return -1;
    return WEXITSTATUS(st);
}

/* What tools say.  `cmd` is programs and their arguments, split at blanks and
 * run with no shell between; several are joined by "; " or " && ", and
 * "echo rc=$?" among them notes the status of the one before.  ">/dev/null"
 * drops a program's output; "2>&1" is what happens anyway.  Anything else of a
 * shell's is refused.  stdout and stderr go to a buffer the next call
 * overwrites.  *status, if wanted, is the last exit status, or -1. */
static const char *tool_run(const char *cmd, int *status) {
    enum { OUT = 262144, LINE = 4096, ARGS = 40 };
    static char out[OUT], line[LINE];
    static const char *argv[ARGS + 1];
    int rc = -1, skip = 0;
    size_t len = 0;
    out[0] = '\0';
    int n = snprintf(line, sizeof line, "%s", cmd);
    int bad = n <= 0 || (size_t)n >= sizeof line;
    for (char *c = bad ? NULL : line, *next = NULL; c && !bad; c = next) {
        char *semi = strstr(c, "; "), *amp = strstr(c, " && ");
        int and_then = amp && (!semi || amp < semi);
        char *cut = and_then ? amp : semi;
        next = NULL;
        if (cut) {
            *cut = '\0';
            next = cut + (and_then ? 4 : 2);
        }
        int skipped = skip;
        if (!strcmp(c, "echo rc=$?")) {
            int w = skipped ? 0 : snprintf(out + len, sizeof out - len, "rc=%d\n", rc);
            if (w > 0 && (size_t)w < sizeof out - len)
                len += (size_t)w;
        } else {
            int argc = 0, quiet = 0;
            char *save = NULL;
            for (char *w = strtok_r(c, " ", &save); w; w = strtok_r(NULL, " ", &save)) {
                if (!strcmp(w, "2>&1"))
                    continue;
                if (!strcmp(w, ">/dev/null"))
                    quiet = 1;
                else if (argc == ARGS || strpbrk(w, "|&;<>$'\"*`"))
                    bad = 1;
                else
                    argv[argc++] = w;
            }
            argv[argc] = NULL;
            bad |= !argc;
            if (!bad && !skipped && len + 1 < sizeof out) {
                rc = run_argv(argv, out + len, sizeof out - len);
                if (quiet)
                    out[len] = '\0';
                len += strlen(out + len);
            }
        }
        skip = and_then && (skipped || rc != 0);
    }
    if (bad) {
        printf("FAIL: not programs and their arguments: %s\n", cmd);
        exit(1);
    }
    if (status)
        *status = rc;
    return out;
}

static const char *tool_says(const char *cmd) {
    return tool_run(cmd, NULL);
}

/* Append the whole of `from` to `to`, made if it is not there. */
static int append_file(const char *from, const char *to) {
    enum { CHUNK = 65536 };
    int in = open(from, O_RDONLY), out = open(to, O_WRONLY | O_CREAT | O_APPEND, 0666);
    uint8_t *b = malloc(CHUNK);
    ssize_t r = -1;
    if (in >= 0 && out >= 0 && b)
        while ((r = read(in, b, CHUNK)) > 0)
            if (write(out, b, (size_t)r) != r) {
                r = -1;
                break;
            }
    free(b);
    if (in >= 0)
        close(in);
    if (out >= 0)
        close(out);
    return r ? -1 : 0;
}

/* Give the file n bytes, making it if need be. */
static int set_size(const char *path, off_t n) {
    int fd = open(path, O_WRONLY | O_CREAT, 0666);
    int rc = fd >= 0 ? ftruncate(fd, n) : -1;
    if (fd >= 0)
        close(fd);
    return rc;
}

/* Leave only the last line of s. */
static void last_line(char *s) {
    size_t n = strlen(s), a = n && s[n - 1] == '\n' ? n - 1 : n;
    while (a && s[a - 1] != '\n')
        a--;
    memmove(s, s + a, n - a + 1);
}

/* Copy n bytes of one file to another, the rest of the target kept. */
static int copy_at(const char *from, off_t at, const char *to, off_t where, size_t n) {
    int in = open(from, O_RDONLY), out = open(to, O_WRONLY | O_CREAT, 0666);
    uint8_t *b = malloc(n);
    int rc = in >= 0 && out >= 0 && b && pread(in, b, n, at) == (ssize_t)n &&
             pwrite(out, b, n, where) == (ssize_t)n ? 0 : -1;
    free(b);
    if (in >= 0)
        close(in);
    if (out >= 0)
        close(out);
    return rc;
}

/* The decimal number after `key` in `s`, and where it ends. */
static int count_after(const char *s, const char *key, unsigned long *v,
                       const char **end) {
    const char *p = strstr(s, key);
    if (!p)
        return 0;
    p += strlen(key);
    char *e;
    errno = 0;
    *v = strtoul(p, &e, 10);
    *end = e;
    return !errno && e != p;
}

/* Run fsck -f and return whether it reports a clean filesystem (no errors, no
 * missing, no duplicate blocks). */
static int fsck_is_clean(const char *name, const char *img) {
    char cmd[512];
    snprintf(cmd, sizeof cmd, "./fsck.filsys -f -v %s %s", name, img);
    const char *out = tool_says(cmd);
    return strstr(out, "errors=0") && strstr(out, "missing=0") && strstr(out, "dup=0");
}

/* Run fsck -f and return whether it reports no duplicate blocks (the aliasing
 * invariant -- leaks are acceptable, but a block in two places is not). */
static int fsck_dup_zero(const char *name, const char *img) {
    char cmd[512];
    snprintf(cmd, sizeof cmd, "./fsck.filsys -f -v %s %s", name, img);
    const char *out = tool_says(cmd);
    return strstr(out, "dup=0") != NULL;
}

/* Open the image read-only, run the in-process integrity check, and classify
 * the report (D = aliasing, B = leak, C = inconsistency, A = clean).  The
 * crash-prefix and fault-injection drivers use this to assert a per-mutator
 * worst-class bound instead of collapsing the report to a boolean; an image
 * that will not open is D (the most severe). */
static filsys_fail_class_t classify_image(int edition, const char *img) {
    filsys_t *fs;
    if (filsys_open(&fs, edition, img, 1, 0, 0, 0, NULL) != 0)
        return FILSYS_CK_D;
    filsys_check_t rep;
    filsys_invariants(fs, &rep);
    filsys_fail_class_t cls = filsys_classify(&rep);
    filsys_close(fs);
    return cls;
}

/* Run preen (-p -f: reconnect orphans, fix link counts) then salvage (-s:
 * rebuild the free list), then fsck -f; return whether the repaired filesystem
 * is clean.  The two families need different tools: an orphan is a namespace
 * defect (preen), a leaked block is a free-space defect (salvage); running both
 * in this order is safe because salvage roots in the i-list.  Neither exit code
 * is the signal -- preen/salvage exit non-zero when they *find* (and fix). */
static int fsck_recover_clean(const char *name, const char *img) {
    char cmd[512];
    snprintf(cmd, sizeof cmd, "./fsck.filsys -p -f -v %s %s", name, img);
    tool_says(cmd);
    snprintf(cmd, sizeof cmd, "./fsck.filsys -s -v %s %s", name, img);
    tool_says(cmd);
    return fsck_is_clean(name, img);
}

/* Run fsck -f and extract its free-block and free-inode counts (fsck computes
 * both by walking the free list and i-list, independent of any superblock
 * totals).  Returns 0 and sets *fblocks and *finodes, or -1 if it cannot parse the
 * summary line. */
static int fsck_free_counts(const char *name, const char *img,
                            uint64_t *fblocks, uint64_t *finodes) {
    char cmd[512];
    snprintf(cmd, sizeof cmd, "./fsck.filsys -f -v %s %s", name, img);
    const char *out = tool_says(cmd);

    unsigned long fbv, used, total;
    const char *end;
    if (!count_after(out, "free blocks=", &fbv, &end) ||
        !count_after(out, "inodes=", &used, &end) || *end != '/' ||
        !count_after(end, "/", &total, &end))
        return -1;
    *fblocks = fbv;
    *finodes = total - used;
    return 0;
}

/* One row per format.  Everything here is derived from the shared edition table
 * (filsys_format_nth) and the descriptor: the mkfs block count (0 = the fixed
 * PDP-7 size), the direct-block capacity (ndaddr * bsize -- the byte count at
 * which a write forces large-file/indirect mode), and the size-field ceiling
 * (ops->max_file). */
struct fmt {
    int         edition;
    const char *name;
    int         blocks;
    uint32_t    nblk;      /* ownership-table size: covers the whole data area
                            * (PDP-7's mkfs `blocks` is 0, but its data area runs
                            * to block P7_KDATA, so the two differ) */
    uint64_t    maxfile;
    uint64_t    direct;
    uint32_t    bsize;
    int         iflnk;
    int         noprobe;
    int         nowrite;
};

/* Fill one row from the shared table; returns 0 past the end, -1 for a row with
 * no engine, 1 on success.  A format with `nowrite` is left out of every test
 * that writes to an opened volume. */
static int fmt_at(size_t i, struct fmt *out) {
    const filsys_format_t *f = filsys_format_nth(i);
    if (!f)
        return 0;
    filsys_desc_t desc = filsys_getformat(f->edition);
    if (!desc.ops)
        return 0;
    out->edition = f->edition;
    out->name    = f->name;
    out->blocks  = (f->edition == FILSYS_PDP7) ? 0 : 4000;
    if (f->edition == FILSYS_UFS1) {
        /* the block size is the volume's: mkfs's default.  `blocks` stays in
         * 512-byte sectors. */
        desc.bsize = 16384;
        desc.nindir = 16384 / 4;
        out->blocks = 32000;
    }
    if (f->edition == FILSYS_UFS2) {
        desc.bsize = 32768;
        desc.nindir = 32768 / 8;
        out->blocks = 64000;
    }
    out->nowrite = desc.nowrite;
    out->nblk    = (f->edition == FILSYS_PDP7) ? P7_KDATA : (uint32_t)out->blocks;
    out->direct  = (uint64_t)desc.ndaddr * desc.bsize;
    out->bsize   = desc.bsize;
    out->iflnk   = desc.iflnk != 0;
    out->maxfile = desc.ops->max_file(&desc);
    out->noprobe = desc.noprobe;
    return 1;
}

/* Create `path`, write `size` bytes of a deterministic 7-bit pattern (the
 * PDP-7 packs two 7-bit chars per word), read them back, and require the
 * round-trip and the reported size to match.  Returns 1 on success. */
static int write_verify(filsys_t *fs, const char *path, uint64_t size) {
    uint8_t *buf = malloc(size ? size : 1);
    uint8_t *back = malloc(size ? size : 1);
    if (!buf || !back) {
        free(buf); free(back);
        return 0;
    }
    for (uint64_t i = 0; i < size; i++)
        buf[i] = (uint8_t)(i & 0x7f);   /* 7-bit: survives PDP-7 packing */

    filsys_create(fs, path, 0644, 0, 0, NULL);
    if (filsys_write(fs, path, buf, (size_t)size, 0) != (int)size) {
        free(buf); free(back);
        return 0;
    }
    memset(back, 0, size);
    if (filsys_read(fs, path, back, (size_t)size, 0) != (int)size ||
        memcmp(buf, back, size) != 0) {
        free(buf); free(back);
        return 0;
    }

    uint32_t ino;
    filsys_inode_t ip;
    if (filsys_lookup(fs, path, &ino, &ip) != 0) {
        free(buf); free(back);
        return 0;
    }
    free(buf); free(back);
    return (uint64_t)ip.size == size;
}

/* st_blocks (512-byte units) for `path`, or -1 on lookup failure. */
static long stat_blocks(filsys_t *fs, const char *path) {
    uint32_t ino;
    filsys_inode_t ip;
    filsys_stat_t st;
    if (filsys_lookup(fs, path, &ino, &ip))
        return -1;
    if (filsys_stat_inode(fs, &ip, &st))
        return -1;
    return (long)((st.bytes + 511) / 512);
}

static void run(const struct fmt *f) {
    char img[64];
    snprintf(img, sizeof img, "test_matrix_%s.img", f->name);
    unlink(img);

    if (mkfs_image(f->edition, img, f->blocks, NULL) != 0) {
        ok(f->name, 0);
        fprintf(stderr, "  mkfs failed\n");
        return;
    }

    filsys_t *fs;
    if (filsys_open(&fs, f->edition, img, 0, 0, 0, 0, NULL)) {
        ok(f->name, 0);
        fprintf(stderr, "  open failed\n");
        unlink(img);
        return;
    }

    /* A second read-write open of the same image must be refused by the
     * advisory lock (two allocators would hand out the same block).  The lock
     * guards against a second *process* -- OFD locks (Linux) are
     * per-open-description, but POSIX record locks (the BSDs/macOS) are
     * per-process, so a same-process double-open cannot be detected there.
     * Fork a child to exercise the cross-process guarantee, which every host's
     * lock model enforces. */
    {
        pid_t pid = fork();
        if (pid == 0) {
            filsys_t *fs2 = NULL;
            _exit(filsys_open(&fs2, f->edition, img, 0, 0, 0, 0, NULL) == -EBUSY
                  ? 0 : 1);
        }
        int st = 0;
        if (pid > 0)
            waitpid(pid, &st, 0);
        ok("second RW open rejected (lock)",
           pid > 0 && WIFEXITED(st) && WEXITSTATUS(st) == 0);
    }

    /* The sizes that bit us: odd bytes (a half-full trailing word), the exact
     * direct->indirect promotion boundary, and a large write to force every
     * indirect level.  `large` is the exact size-field ceiling when that is
     * small enough to materialise (PDP-7, V1). */
    uint64_t large = f->maxfile < 200000 ? f->maxfile : 200000;
    uint64_t sizes[] = { 1, 127, f->direct - 1, f->direct, f->direct + 1, large };
    for (size_t i = 0; i < sizeof sizes / sizeof sizes[0]; i++) {
        char what[96];
        snprintf(what, sizeof what, "%s write/read %lluB", f->name,
                 (unsigned long long)sizes[i]);
        ok(what, write_verify(fs, "/big", sizes[i]));
        filsys_unlink(fs, "/big", 0);
    }

    /* One byte past the size-field ceiling must fail EFBIG and leak nothing. */
    {
        char one = 'x';
        filsys_create(fs, "/big", 0644, 0, 0, NULL);
        ok("oversized write EFBIG",
           filsys_write(fs, "/big", &one, 1, (off_t)f->maxfile) == -EFBIG);
        filsys_unlink(fs, "/big", 0);
    }

    /* Overflow boundaries: a negative offset, a size that would wrap the
     * uint32_t size field, an offset straddling the ceiling, and the truncate
     * mirror images.  Each must be rejected before any block is allocated. */
    {
        char one = 'x';
        filsys_create(fs, "/big", 0644, 0, 0, NULL);
        ok("write off=-1 EINVAL", filsys_write(fs, "/big", &one, 1, -1) == -EINVAL);
        /* At offset 1, not 0: on a 32-bit host SIZE_MAX is V8's whole
         * 32-bit ceiling, so a write of it at 0 is in bounds (and reads 4 GiB
         * from `one`).  At 1 it passes the ceiling on every host, and the
         * sum wraps both a uint32_t and, on 64-bit hosts, a uint64_t. */
        ok("write size=SIZE_MAX EFBIG",
           filsys_write(fs, "/big", &one, (size_t)-1, 1) == -EFBIG);
        ok("write straddles ceiling EFBIG",
           f->maxfile > 0 &&
           filsys_write(fs, "/big", &one, 2, (off_t)(f->maxfile - 1)) == -EFBIG);
        ok("truncate -1 EFBIG", filsys_truncate(fs, "/big", -1) == -EFBIG);
        ok("truncate past ceiling EFBIG",
           filsys_truncate(fs, "/big", (off_t)f->maxfile + 1) == -EFBIG);
        filsys_unlink(fs, "/big", 0);
    }

    /* Truncate cycles: write large, then shrink/grow/zero; the freed indirect
     * blocks must all return to the free list (fsck below reports missing=0). */
    {
        uint8_t *buf = malloc(large ? large : 1);
        memset(buf, 'T', large);
        filsys_create(fs, "/big", 0644, 0, 0, NULL);
        ok("truncate pre-write", filsys_write(fs, "/big", buf, (size_t)large, 0) == (int)large);
        ok("truncate down", filsys_truncate(fs, "/big", (off_t)(large / 2)) == 0);
        ok("truncate up", filsys_truncate(fs, "/big", (off_t)large) == 0);
        ok("truncate small", filsys_truncate(fs, "/big", 100) == 0);
        ok("truncate zero", filsys_truncate(fs, "/big", 0) == 0);
        filsys_unlink(fs, "/big", 0);
        free(buf);
    }

    /* st_blocks: POSIX 512-byte units of blocks actually allocated, not the
     * size-derived fs-block count.  A hole (zero block address) allocates
     * nothing; an indirect block itself is allocated and must be counted. */
    {
        uint32_t bsize = f->bsize;
        uint8_t *b = malloc(bsize + 1);
        memset(b, 'a', bsize + 1);

        filsys_create(fs, "/s1", 0644, 0, 0, NULL);
        filsys_write(fs, "/s1", b, bsize, 0);
        ok("st_blocks one block (512-unit)",
           stat_blocks(fs, "/s1") == (long)((bsize + 511) / 512));

        filsys_create(fs, "/s2", 0644, 0, 0, NULL);
        filsys_write(fs, "/s2", b, bsize + 1, 0);
        /* FFS ends a small file in fragments: a block and one of 2048 */
        ok("st_blocks two blocks",
           stat_blocks(fs, "/s2") ==
               (long)((f->edition == FILSYS_UFS1 ? bsize + 2048
                       : f->edition == FILSYS_UFS2 ? bsize + bsize / 8
                                                   : 2 * bsize + 511) / 512));

        filsys_create(fs, "/s3", 0644, 0, 0, NULL);
        filsys_truncate(fs, "/s3", 1048576);
        ok("st_blocks sparse == 0", stat_blocks(fs, "/s3") == 0);

        /* direct+1 bytes forces one indirect block past the direct slots; that
         * block is allocated, so the count must exceed the direct data alone. */
        uint8_t *big = malloc(f->direct + 1);
        memset(big, 'b', f->direct + 1);
        filsys_create(fs, "/s4", 0644, 0, 0, NULL);
        filsys_write(fs, "/s4", big, f->direct + 1, 0);
        ok("st_blocks counts indirect block",
           stat_blocks(fs, "/s4") * 512 >= (long)(f->direct + bsize));
        free(big);
        free(b);
    }

    /* Symlinks: only the editions that carry IFLNK (V8 family, 2.11BSD). */
    {
        static const char tgt[] = "/some/target";
        char buf[64] = "";
        if (f->iflnk) {
            ok("symlink create", filsys_symlink(fs, tgt, "/lnk") == 0);
            ssize_t n = filsys_readlink(fs, "/lnk", buf, sizeof buf);
            ok("readlink target", n == (ssize_t)strlen(tgt) &&
               memcmp(buf, tgt, strlen(tgt)) == 0);

            /* readlink truncation is silent (POSIX: no trailing NUL, returns
             * min(target, bufsiz)).  Pin the equal / one-over / far-over
             * boundaries so a wrong-by-one in the clamp can't hide. */
            char tgt2[256], b[64];
            size_t lens[] = { sizeof b, sizeof b + 1, sizeof tgt2 - 1 };
            for (size_t i = 0; i < sizeof lens / sizeof lens[0]; i++) {
                size_t L = lens[i];
                for (size_t j = 0; j < L; j++)
                    tgt2[j] = (char)('a' + (j % 26));
                tgt2[L] = 0;
                char what[96];
                snprintf(what, sizeof what, "readlink truncate @%zu", L);
                if (filsys_symlink(fs, tgt2, "/lnk2") != 0) {
                    ok(what, 0);
                    continue;
                }
                ssize_t m = filsys_readlink(fs, "/lnk2", b, sizeof b);
                size_t want = L < sizeof b ? L : sizeof b;
                ok(what, m == (ssize_t)want && memcmp(b, tgt2, want) == 0);
                filsys_unlink(fs, "/lnk2", 0);
            }
        } else {
            ok("symlink rejected (predates IFLNK)",
               filsys_symlink(fs, tgt, "/lnk") == -ENOSYS);
        }
    }

    /* Ownership that doesn't fit the 16-bit field must be rejected, not
     * silently truncated (a uid of 70000 would wrap to 4464). */
    if (filsys_getformat(f->edition).uid_max > 0xffff) {
        uint32_t ino;
        filsys_inode_t ip;
        ok("create keeps a 32-bit uid",
           filsys_create(fs, "/biguid", 0644, 70000, 0, NULL) == 0 &&
           filsys_lookup(fs, "/biguid", &ino, &ip) == 0 && ip.uid == 70000);
        filsys_unlink(fs, "/biguid", 0);
    } else {
        ok("create rejects oversized uid",
           filsys_create(fs, "/biguid", 0644, 70000, 0, NULL) == -EINVAL);
    }

    /* Ino-keyed read/write: an open descriptor reads by inode, not path. */
    {
        uint8_t wbuf[32], rbuf[32] = {0};
        for (int i = 0; i < 32; i++) wbuf[i] = (uint8_t)i;
        filsys_create(fs, "/ino", 0644, 0, 0, NULL);
        filsys_write(fs, "/ino", wbuf, sizeof wbuf, 0);
        uint32_t ino; filsys_inode_t ip;
        filsys_lookup(fs, "/ino", &ino, &ip);
        ok("read_ino round-trip",
           filsys_read_ino(fs, ino, rbuf, sizeof rbuf, 0) == (ssize_t)sizeof rbuf &&
           memcmp(wbuf, rbuf, sizeof wbuf) == 0);
        /* rename NOREPLACE: refuse to clobber, allow a fresh target */
        filsys_create(fs, "/ino2", 0644, 0, 0, NULL);
        ok("rename NOREPLACE over existing",
           filsys_rename(fs, "/ino", "/ino2", 1, 0) == -EEXIST);
        ok("rename NOREPLACE fresh",
           filsys_rename(fs, "/ino", "/ino3", 1, 0) == 0);
    }

    /* deferred unlink (hard_remove): an inode survives its name when the
     * frontend asks the engine to defer the free; the data must stay readable
     * and be freed by filsys_free_ino, not before. */
    {
        filsys_statfs_t st0;
        filsys_statfs(fs, &st0);   /* free blocks before (for the leak check) */
        uint8_t wbuf[32], rbuf[32] = {0};
        for (int i = 0; i < 32; i++) wbuf[i] = (uint8_t)(i + 1);
        filsys_create(fs, "/open", 0644, 0, 0, NULL);
        filsys_write(fs, "/open", wbuf, sizeof wbuf, 0);
        uint32_t ino; filsys_inode_t ip;
        filsys_lookup(fs, "/open", &ino, &ip);
        ok("deferred unlink", filsys_unlink(fs, "/open", 1) == 0);
        ok("read after deferred unlink",
           filsys_read_ino(fs, ino, rbuf, sizeof rbuf, 0) == (ssize_t)sizeof rbuf &&
           memcmp(wbuf, rbuf, sizeof wbuf) == 0);
        ok("free_ino frees", filsys_free_ino(fs, ino) == 0);
        filsys_statfs_t st1;
        filsys_statfs(fs, &st1);
        ok("deferred-unlink blocks freed", st1.bfree == st0.bfree);
    }

    /* deferred rename-over (hard_remove): renaming /b over the open /a must not
     * free /a's inode -- that would strand the handle and let the next create()
     * reuse the number (the data-destroying bug).  The replaced inode survives
     * until filsys_free_ino. */
    {
        uint8_t ab[32], bb[32], rb[32] = {0};
        for (int i = 0; i < 32; i++) { ab[i] = 0x55; bb[i] = 0x2a; }   /* 7-bit: survives PDP-7 packing */
        filsys_create(fs, "/a", 0644, 0, 0, NULL);
        filsys_write(fs, "/a", ab, sizeof ab, 0);
        filsys_create(fs, "/b", 0644, 0, 0, NULL);
        filsys_write(fs, "/b", bb, sizeof bb, 0);
        uint32_t ino; filsys_inode_t ip;
        filsys_lookup(fs, "/a", &ino, &ip);
        ok("rename-over: defer", filsys_rename(fs, "/b", "/a", 0, 1) == 0);
        ok("rename-over: read survives",
           filsys_read_ino(fs, ino, rb, sizeof rb, 0) == (ssize_t)sizeof rb &&
           memcmp(ab, rb, sizeof ab) == 0);
        uint32_t cino; filsys_inode_t cip;
        filsys_create(fs, "/c", 0644, 0, 0, NULL);
        filsys_lookup(fs, "/c", &cino, &cip);
        ok("rename-over: inode not reused", cino != ino);
        ok("rename-over: free", filsys_free_ino(fs, ino) == 0);
    }

    filsys_close(fs);
    ok("fsck clean", fsck_is_clean(f->name, img));
    unlink(img);
}

/* mkfs argument validation: reject a size the format cannot honor.  These are
 * deterministic and image-free. */
static void mkfs_validation(void) {
    /* V1: 7000 blocks overflows the superblock bitmaps (max is 6528). */
    unlink("test_matrix_v1big.img");
    int rc = mkfs_image(FILSYS_V1, "test_matrix_v1big.img", 7000, NULL);
    ok("v1 mkfs rejects oversized volume", rc != 0);
    unlink("test_matrix_v1big.img");

    /* PDP-7: any size argument is rejected (the RB09 geometry is fixed). */
    unlink("test_matrix_p7sized.img");
    rc = mkfs_image(FILSYS_PDP7, "test_matrix_p7sized.img", 500, NULL);
    ok("v0 mkfs rejects size argument", rc != 0);
    unlink("test_matrix_p7sized.img");
}

/* Fresh-mkfs cleanliness: mkfs at several volume sizes per format, then fsck
 * must report a clean filesystem.  The PDP-7's size is fixed by the RB09
 * geometry, so it gets one sizeless mkfs. */
static void mkfs_cleanliness(void) {
    /* sizes in blocks; all under V1's 6528-block superblock-bitmap ceiling */
    static const int sizes[] = { 100, 1000, 4000, 6500 };

    for (size_t i = 0; ; i++) {
        struct fmt f;
        int frc = fmt_at(i, &f);
        if (!frc)
            break;
        if (frc < 0)
            continue;

        if (f.edition == FILSYS_PDP7) {
            skip_for(f.name, "mkfs at several sizes", "the size is fixed by the RB09 disk");
            char img[64];
            snprintf(img, sizeof img, "test_matrix_%s_fixed.img", f.name);
            unlink(img);
            if (mkfs_image(f.edition, img, 0, NULL) != 0) { ok("v0 mkfs", 0); unlink(img); continue; }
            ok("v0 fsck-clean (fixed size)", fsck_is_clean(f.name, img));
            unlink(img);
            continue;
        }

        for (size_t s = 0; s < sizeof sizes / sizeof sizes[0]; s++) {
            char img[64], what[96];
            snprintf(img, sizeof img, "test_matrix_%s_%d.img", f.name, sizes[s]);
            unlink(img);
            /* UFS counts 512-byte sectors, and needs more of them */
            int count = f.edition == FILSYS_UFS1 ? 8 * sizes[s]
                      : f.edition == FILSYS_UFS2 ? 16 * sizes[s] : sizes[s];
            if (mkfs_image(f.edition, img, count, NULL) != 0) {
                snprintf(what, sizeof what, "%s mkfs @ %d blocks", f.name, sizes[s]);
                ok(what, 0);
                unlink(img);
                continue;
            }
            snprintf(what, sizeof what, "%s fsck-clean @ %d blocks", f.name, sizes[s]);
            ok(what, fsck_is_clean(f.name, img));
            unlink(img);
        }
    }
}

/* The badino invariant.  A descriptor whose mkfs reserves a nameless inode as
 * the bad-block file (v7 and its 32V/Coherent/Xenix/2.9BSD/SysIII/SysV
 * derivatives, plus 2.11BSD: inode 1, seeded with a regular-file mode and no
 * directory entry) is allocated yet unreferenced by construction.  check.c's
 * orphan report must exclude fmt->badino, or fsck flags every freshly-mkfs'd
 * image of those editions as having an unreferenced inode.  Pin both halves:
 * the reserved inode really is allocated (and only where the descriptor says
 * so), and fsck still reports the image clean (so it is not misread as an
 * orphan).  Editions whose descriptor leaves badino == 0 assert only the latter,
 * which fails if any nameless inode is seeded without the matching exclusion. */
static void badino_consistency(void) {
    for (size_t i = 0; ; i++) {
        struct fmt f;
        int frc = fmt_at(i, &f);
        if (!frc)
            break;
        if (frc < 0)
            continue;

        char img[64], what[96];
        snprintf(img, sizeof img, "test_matrix_%s_badino.img", f.name);
        unlink(img);
        if (mkfs_image(f.edition, img, f.blocks, NULL) != 0) { ok("badino mkfs", 0); unlink(img); continue; }

        filsys_desc_t desc = filsys_getformat(f.edition);
        if (desc.badino) {
            filsys_t *fs;
            if (filsys_open(&fs, f.edition, img, 0, 0, 0, 0, NULL)) {
                ok("badino open", 0); unlink(img); continue;
            }
            filsys_inode_t ip;
            int rd = filsys_read_inode(fs, desc.badino, &ip);
            snprintf(what, sizeof what, "%s reserved badino %u allocated",
                     f.name, desc.badino);
            ok(what, rd == 0 && (ip.mode & desc.ifmt) == desc.ifreg);
            filsys_close(fs);
        }
        snprintf(what, sizeof what, "%s fsck-clean w/ nameless badino", f.name);
        ok(what, fsck_is_clean(f.name, img));
        unlink(img);
    }
}

/* V6 large files: a write past the seven single-indirect slots (7 * 256 = 1792
 * blocks) forces slot 7, the double-indirect slot.  Before the shared
 * block-tree walk, V6's checker walked slot 7 single-level, so the second-level
 * data blocks went unmarked and fsck reported them missing.  This pins the fix:
 * the walk must descend slot 7 as a double-indirect block. */
static void v6_large_file(void) {
    char img[64];
    snprintf(img, sizeof img, "test_matrix_v6big.img");
    unlink(img);
    if (mkfs_image(FILSYS_V6, img, 4000, NULL) != 0) { ok("v6 large mkfs", 0); unlink(img); return; }

    filsys_t *fs;
    if (filsys_open(&fs, FILSYS_V6, img, 0, 0, 0, 0, NULL)) {
        ok("v6 large open", 0); unlink(img); return;
    }

    size_t bytes = 2000 * 512;   /* 2000 blocks: past the 1792-block boundary */
    uint8_t *buf = malloc(bytes);
    uint8_t *back = malloc(bytes);
    int write_ok = 0, read_ok = 0;
    if (buf && back) {
        memset(buf, 'V', bytes);
        filsys_create(fs, "/big", 0644, 0, 0, NULL);
        write_ok = filsys_write(fs, "/big", buf, bytes, 0) == (int)bytes;
        if (write_ok) {
            memset(back, 0, bytes);
            read_ok = filsys_read(fs, "/big", back, bytes, 0) == (int)bytes &&
                      memcmp(buf, back, bytes) == 0;
        }
    }
    ok("v6 large write", write_ok);
    ok("v6 large read", read_ok);
    free(buf);
    free(back);
    filsys_close(fs);
    ok("v6 large fsck clean", fsck_is_clean("v6", img));
    unlink(img);
}

/* V7 triple indirect: the triple slot di_addr[12] is only reached past
 * 10 direct + 128 single + 128² double = 16522 blocks (~8.07 MiB).  run()'s
 * largest write (200000 bytes) stops in double-indirect, so this pins the third
 * level: write 9 MiB, read it back, and require fsck to still be clean. */
static void v7_triple_indirect(void) {
    char img[64];
    snprintf(img, sizeof img, "test_matrix_v7triple.img");
    unlink(img);
    if (mkfs_image(FILSYS_V7, img, 22000, NULL) != 0) { ok("v7 triple mkfs", 0); unlink(img); return; }

    filsys_t *fs;
    if (filsys_open(&fs, FILSYS_V7, img, 0, 0, 0, 0, NULL)) {
        ok("v7 triple open", 0); unlink(img); return;
    }

    size_t bytes = 9 * 1024 * 1024;   /* past 8.07 MiB: forces the triple slot */
    uint8_t *buf = malloc(bytes);
    uint8_t *back = malloc(bytes);
    int write_ok = 0, read_ok = 0;
    if (buf && back) {
        for (size_t i = 0; i < bytes; i++)
            buf[i] = (uint8_t)(i & 0xff);
        filsys_create(fs, "/big", 0644, 0, 0, NULL);
        write_ok = filsys_write(fs, "/big", buf, bytes, 0) == (int)bytes;
        if (write_ok) {
            memset(back, 0, bytes);
            read_ok = filsys_read(fs, "/big", back, bytes, 0) == (int)bytes &&
                      memcmp(buf, back, bytes) == 0;
        }
    }
    ok("v7 triple write", write_ok);
    ok("v7 triple read", read_ok);
    free(buf);
    free(back);
    filsys_close(fs);
    ok("v7 triple fsck clean", fsck_is_clean("v7", img));
    unlink(img);
}

/* Directory-entry name widths, asserted per edition at 14/30/63/64 characters.
 * This is the regression for the facade bug that hardcoded a 14-character
 * component buffer and rejected 2.11BSD's 63-character names before they
 * reached the backend.  It iterates the shared edition table (filsys_format_nth)
 * so every edition -- including PDP-7, which the earlier hand-written list
 * skipped -- is exercised, and each edition must accept names up to its limit
 * (8 for V1/PDP-7, 14 for the fixed-width formats, 63 for 2.11BSD) and reject
 * beyond it. */
/* mknod(2) of a regular file makes one, by directory inode as by path: the
 * low-level FUSE adapter on OpenBSD creates every file that way. */
static void mknod_regular(void) {
    for (size_t i = 0; ; i++) {
        struct fmt f;
        int frc = fmt_at(i, &f);
        if (!frc)
            break;
        if (frc < 0 || f.nowrite)
            continue;
        char img[64], what[96];
        snprintf(img, sizeof img, "test_matrix_%s_mknod.img", f.name);
        unlink(img);
        filsys_t *fs;
        if (mkfs_image(f.edition, img, f.blocks, NULL) != 0 ||
            filsys_open(&fs, f.edition, img, 0, 0, 0, 0, NULL)) {
            ok("mknod open", 0); unlink(img); continue;
        }
        uint32_t root = filsys_getformat(f.edition).rootino;
        snprintf(what, sizeof what, "%s mknod of a regular file in a directory", f.name);
        ok(what, filsys_mknod_in(fs, root, "r", S_IFREG | 0644, 0, 0, 0) == 0);
        snprintf(what, sizeof what, "%s mknod of a regular file by path", f.name);
        ok(what, filsys_mknod(fs, "/s", S_IFREG | 0644, 0, 0, 0) == 0);
        filsys_close(fs);
        unlink(img);
    }
}

static void namelength(void) {
    static const size_t lens[] = { 14, 30, 63, 64 };
    for (size_t i = 0; ; i++) {
        const filsys_format_t *f = filsys_format_nth(i);
        if (!f)
            break;
        filsys_desc_t desc = filsys_getformat(f->edition);
        if (!desc.ops || desc.nowrite)
            continue;
        size_t max = desc.max_namlen;

        char img[64];
        snprintf(img, sizeof img, "test_matrix_nl_%s.img", f->name);
        unlink(img);
        if (mkfs_image(f->edition, img, f->edition == FILSYS_PDP7 ? 0 :
                       f->edition == FILSYS_UFS1 ? 1000 :
                       f->edition == FILSYS_UFS2 ? 64000 : 100, NULL) != 0) {
            ok("namelength mkfs", 0); continue;
        }
        filsys_t *fs;
        if (filsys_open(&fs, f->edition, img, 0, 0, 0, 0, NULL)) {
            ok("namelength open", 0); unlink(img); continue;
        }
        for (size_t j = 0; j < sizeof lens / sizeof lens[0]; j++) {
            size_t L = lens[j];
            char path[80], what[96];
            path[0] = '/';
            memset(path + 1, 'a', L);
            path[L + 1] = 0;
            int want = (L <= max) ? 0 : -ENAMETOOLONG;
            int got = filsys_create(fs, path, 0644, 0, 0, NULL);
            snprintf(what, sizeof what, "%s %zu-char %s", f->name, L,
                     want == 0 ? "accepted" : "rejected");
            ok(what, got == want);
            if (got == 0) filsys_unlink(fs, path, 0);
        }
        filsys_close(fs);
        unlink(img);
    }
}

/* Crash-consistency: allocator state must reach disk before any reference to an
 * allocated block.  Write a file (allocating blocks and inodes) and, *before*
 * the close that would flush the superblock/bitmap, run fsck: write_inode must
 * have already flushed the allocator, so no block is both free and referenced
 * (dup==0).  Without the fl_dirty flush this fails on every format: the batched
 * superblock leaves the allocated blocks listed free while the inode references
 * them. */
static void crash_consistency(void) {
    for (size_t i = 0; ; i++) {
        struct fmt f;
        int frc = fmt_at(i, &f);
        if (!frc)
            break;
        if (frc < 0 || f.nowrite)
            continue;
        char img[64], what[96];
        snprintf(img, sizeof img, "test_matrix_%s_crash.img", f.name);
        unlink(img);
        if (mkfs_image(f.edition, img, f.blocks, NULL) != 0) { ok("crash mkfs", 0); unlink(img); continue; }

        filsys_t *fs;
        if (filsys_open(&fs, f.edition, img, 0, 0, 0, 0, NULL)) {
            ok("crash open", 0); unlink(img); continue;
        }
        /* Enough blocks to overflow the free-list cache (50/100) and force
         * indirect blocks, so the allocator is genuinely exercised. */
        uint64_t size = f.direct * 12;
        uint8_t *buf = malloc(size ? size : 1);
        memset(buf, 'c', size);
        filsys_create(fs, "/big", 0644, 0, 0, NULL);
        int wr = filsys_write(fs, "/big", buf, (size_t)size, 0);
        free(buf);
        /* FFS writes its group maps at once but the summaries of them at a
         * sync, as the BSD kernels do; after a crash fsck -p puts them right */
        if (f.edition == FILSYS_UFS1 || f.edition == FILSYS_UFS2)
            filsys_sync(fs);
        snprintf(what, sizeof what, "%s crash-consistency", f.name);
        ok(what, wr == (int)size && fsck_is_clean(f.name, img));
        filsys_close(fs);
        unlink(img);
    }
}

/* ---- fault injection ----------------------------------------------------- */

/* A byte-slice transport that fails exactly one read or write (the g_fail_at-th
 * one) with -EIO, then delegates to the real file io.  The mutation's error
 * handling must unwind the partial update to a state with dup==0; salvage must
 * then recover the leaks it is allowed to leave. */
typedef enum { FAIL_NONE, FAIL_WRITE, FAIL_READ } fail_mode_e;
static fail_mode_e g_fmode = FAIL_NONE;
static int g_fail_at;   /* 1-based index of the read/write to fail (0 = never) */
static int g_fcount;    /* reads/writes seen since (re)arm */
static off_t g_fail_off = -1;  /* exact write offset to fail (FAIL_WRITE; -1 = never) */

static int fault_read(filsys_edition_t *fs, void *buf, size_t n, off_t off) {
    if (g_fmode == FAIL_READ && g_fail_at > 0) {
        g_fcount++;
        if (g_fcount == g_fail_at)
            return -EIO;
    }
    return filsys_io_file.read(fs, buf, n, off);
}
static int fault_write(filsys_edition_t *fs, const void *buf, size_t n, off_t off) {
    if (g_fmode == FAIL_WRITE && g_fail_at > 0) {
        g_fcount++;
        if (g_fcount == g_fail_at)
            return -EIO;
    }
    if (g_fmode == FAIL_WRITE && g_fail_off >= 0 && off == g_fail_off)
        return -EIO;
    return filsys_io_file.write(fs, buf, n, off);
}
static const filsys_io_t fault_io = { fault_read, fault_write, NULL, NULL };

/* A write that fails while a block is freed or an inode allocated is reported:
 * fail each write of create and of a truncate long enough to dump free-list
 * blocks, and require an error every time, with a filesystem salvage mends. */
static void free_error_tests(void) {
    static const int editions[] = { FILSYS_V7, FILSYS_PDP7 };
    const char *img = "test_matrix_freeerr.img";
    static uint8_t data[200 * 512];
    memset(data, 'x', sizeof data);
    for (size_t e = 0; e < sizeof editions / sizeof editions[0]; e++) {
        for (int op = 0; op < 2; op++) {
            int reached = 0, silent = 0, built = 1;
            for (int n = 1; built; n++) {
                filsys_t *fs;
                /* PDP-7 has one size, and files of a few hundred blocks only. */
                uint32_t blocks = editions[e] == FILSYS_PDP7 ? 0 : 2000;
                size_t len = editions[e] == FILSYS_PDP7 ? 12800 : sizeof data / 2;
                unlink(img);
                if (mkfs_image(editions[e], img, blocks, NULL) != 0 ||
                    filsys_open(&fs, editions[e], img, 0, 0, 0, 0, NULL)) {
                    built = 0;
                    break;
                }
                if (op) {
                    filsys_create(fs, "/f", 0644, 0, 0, NULL);
                    built = filsys_write(fs, "/f", data, len, 0) == (ssize_t)len;
                }
                filsys_set_io(fs, &fault_io);
                g_fmode = FAIL_WRITE;
                g_fail_at = n;
                g_fcount = 0;
                int rc = op ? filsys_truncate(fs, "/f", 0)
                            : filsys_create(fs, "/g", 0644, 0, 0, NULL);
                int hit = g_fcount >= n;
                g_fmode = FAIL_NONE;
                filsys_close(fs);
                if (!hit)
                    break;
                reached++;
                silent += rc == 0;
            }
            char what[96];
            snprintf(what, sizeof what, "%s %s: no failed write goes unreported",
                     editions[e] == FILSYS_V7 ? "v7" : "pdp7", op ? "truncate" : "create");
            ok(what, built && reached && !silent);
        }
    }
    unlink(img);
}

/* filsys_open_io: a mount with no file, on a transport the caller owns (the
 * way a kernel driver mounts).  The image is held in memory; what it reads
 * must be what the file mount reads, writes must land in the buffer and leave
 * a clean filesystem, and the transport is released exactly once. */
struct memdisk {
    uint8_t *p;
    uint64_t len;
    int released;
};
static int mem_read(filsys_edition_t *fs, void *buf, size_t n, off_t off) {
    struct memdisk *m = fs->io_state;
    if (off < 0 || (uint64_t)off > m->len || n > m->len - (uint64_t)off)
        return -EIO;
    memcpy(buf, m->p + off, n);
    return 0;
}
static int mem_write(filsys_edition_t *fs, const void *buf, size_t n, off_t off) {
    struct memdisk *m = fs->io_state;
    if (off < 0 || (uint64_t)off > m->len || n > m->len - (uint64_t)off)
        return -EIO;
    memcpy(m->p + off, buf, n);
    return 0;
}
static void mem_release(filsys_edition_t *fs) {
    struct memdisk *m = fs->io_state;
    m->released++;
}
static const filsys_io_t mem_io = { mem_read, mem_write, mem_release, NULL };

static int slurp(const char *path, uint8_t **p, uint64_t *len) {
    FILE *f = fopen(path, "rb");
    if (!f)
        return -1;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    *p = malloc(n > 0 ? (size_t)n : 1);
    int rc = n > 0 && *p && fread(*p, 1, (size_t)n, f) == (size_t)n ? 0 : -1;
    fclose(f);
    *len = (uint64_t)n;
    return rc;
}

static void transport_mount_tests(void) {
    const char *img = "test_matrix_io.img", *img2 = "test_matrix_io2.img";
    unlink(img);
    unlink(img2);
    filsys_desc_t d = filsys_getformat(FILSYS_V7);
    size_t big = (size_t)d.ndaddr * d.bsize + 3000;   /* reaches an indirect block */
    uint8_t *data = malloc(big), *back = malloc(big);
    for (size_t i = 0; i < big; i++)
        data[i] = (uint8_t)(i * 7 + 3);
    filsys_t *fs;
    int setup = mkfs_image(FILSYS_V7, img, 4000, NULL) == 0 &&
                filsys_open(&fs, FILSYS_V7, img, 0, 0, 0, 0, NULL) == 0;
    if (setup) {
        setup = filsys_mkdir(fs, "/d", 0755, 0, 0) == 0 &&
                filsys_create(fs, "/d/f", 0644, 0, 0, NULL) == 0 &&
                filsys_write(fs, "/d/f", data, big, 0) == (ssize_t)big;
        filsys_statfs_t sf;
        setup = setup && filsys_statfs(fs, &sf) == 0;
        setup = filsys_close(fs) == 0 && setup;
    }
    struct memdisk m = {0};
    setup = setup && slurp(img, &m.p, &m.len) == 0;
    ok("open_io: setup", setup);
    if (!setup)
        goto out;

    /* read-only: the same bytes, names and totals as the file mount */
    filsys_statfs_t sfile, smem;
    int rc = filsys_open(&fs, FILSYS_V7, img, 1, 0, 0, 0, NULL);
    if (rc == 0) {
        rc = filsys_statfs(fs, &sfile);
        filsys_close(fs);
    }
    rc = rc ? rc : filsys_open_io(&fs, FILSYS_V7, &mem_io, &m, m.len, 1, 0, 0,
                                  NULL, 0, NULL);
    ok("open_io: read-only mount", rc == 0);
    if (rc == 0) {
        uint32_t dino = 0, fino = 0;
        int walked = filsys_walk(fs, filsys_rootino(fs), "d", &dino) == 0 &&
                     filsys_walk(fs, dino, "f", &fino) == 0;
        ok("open_io: walk /d/f", walked);
        memset(back, 0, big);
        ok("open_io: reads what was written",
           walked && filsys_read_ino(fs, fino, back, big, 0) == (ssize_t)big &&
           memcmp(back, data, big) == 0);
        ok("open_io: statfs matches the file mount",
           filsys_statfs(fs, &smem) == 0 && smem.blocks == sfile.blocks &&
           smem.bfree == sfile.bfree && smem.files == sfile.files &&
           smem.ffree == sfile.ffree);
        ok("open_io: a read-only mount refuses a write",
           filsys_create(fs, "/x", 0644, 0, 0, NULL) == -EROFS);
        ok("open_io: close", filsys_close(fs) == 0);
        ok("open_io: transport released once", m.released == 1);
    }

    /* read-write: the writes land in the buffer and the image stays clean */
    m.released = 0;
    rc = filsys_open_io(&fs, FILSYS_V7, &mem_io, &m, m.len, 0, 0, 0, NULL, 0, NULL);
    ok("open_io: read-write mount", rc == 0);
    if (rc == 0) {
        int w = filsys_create(fs, "/d/g", 0644, 0, 0, NULL) == 0 &&
                filsys_write(fs, "/d/g", "hello", 5, 0) == 5 &&
                filsys_unlink(fs, "/d/f", 0) == 0;
        ok("open_io: write, create, unlink", w);
        ok("open_io: close flushes", filsys_close(fs) == 0 && m.released == 1);
        FILE *f = fopen(img2, "wb");
        int saved = f && fwrite(m.p, 1, (size_t)m.len, f) == (size_t)m.len;
        if (f)
            saved = fclose(f) == 0 && saved;
        ok("open_io: the buffer's image is clean", saved && fsck_is_clean("v7", img2));
        char got[8] = "";
        uint32_t ino;
        filsys_inode_t ip;
        rc = filsys_open(&fs, FILSYS_V7, img2, 1, 0, 0, 0, NULL);
        if (rc == 0) {
            ok("open_io: the file mount sees the writes",
               filsys_read(fs, "/d/g", got, 5, 0) == 5 && memcmp(got, "hello", 5) == 0 &&
               filsys_lookup(fs, "/d/f", &ino, &ip) == -ENOENT);
            filsys_close(fs);
        } else {
            ok("open_io: the file mount sees the writes", 0);
        }
    }

    /* refusals: the transport is released when a started open fails */
    m.released = 0;
    ok("open_io: no transport state -> EINVAL",
       filsys_open_io(&fs, FILSYS_V7, &mem_io, NULL, m.len, 1, 0, 0, NULL, 0, NULL) == -EINVAL);
    ok("open_io: V1 opens its own file -> EINVAL",
       filsys_open_io(&fs, FILSYS_V1, &mem_io, &m, m.len, 1, 0, 0, NULL, 0, NULL) == -EINVAL);
    ok("open_io: a transport shorter than the filesystem -> EINVAL, released",
       filsys_open_io(&fs, FILSYS_V7, &mem_io, &m, m.len / 2, 1, 0, 0, NULL, 0, NULL) == -EINVAL &&
       m.released == 1);
out:
    free(m.p);
    free(data);
    free(back);
    unlink(img);
    unlink(img2);
}

/* st_blocks error channel: an unreadable indirect block must make
 * filsys_stat_ino fail with -EIO, not silently report st_blocks == 0.  Drive
 * the indirect read through the fault-injection transport: count the reads a
 * clean stat performs, then fail the last one (the indirect block is read
 * last, after the inode) and require the error to propagate. */
static void stat_blocks_eio(void) {
    char img[64] = "test_matrix_stblk_eio.img";
    unlink(img);
    filsys_desc_t d = filsys_getformat(FILSYS_V7);
    uint64_t direct = (uint64_t)d.ndaddr * d.bsize;
    if (mkfs_image(FILSYS_V7, img, 4000, NULL) != 0) {
        ok("st_blocks eio mkfs", 0);
        return;
    }
    filsys_t *fs;
    if (filsys_open(&fs, FILSYS_V7, img, 0, 0, 0, 0, NULL)) {
        ok("st_blocks eio open", 0);
        unlink(img);
        return;
    }

    /* one byte past the direct slots forces a single indirect block */
    uint8_t *buf = malloc(direct + 1);
    memset(buf, 'b', direct + 1);
    filsys_create(fs, "/f", 0644, 0, 0, NULL);
    ssize_t wr = filsys_write(fs, "/f", buf, (size_t)(direct + 1), 0);
    free(buf);
    filsys_inode_t ip;
    uint32_t ino;
    if (wr != (ssize_t)(direct + 1) || filsys_lookup(fs, "/f", &ino, &ip)) {
        ok("st_blocks eio setup", 0);
        filsys_close(fs);
        unlink(img);
        return;
    }

    /* count the reads a clean stat performs (arm, never fail, then disarm) */
    filsys_stat_t st;
    g_fmode = FAIL_READ;
    g_fail_at = 0x7fffffff;   /* count every read without failing */
    g_fcount = 0;
    filsys_set_io(fs, &fault_io);
    int rc = filsys_stat_ino(fs, ino, &st);
    int total = g_fcount;
    g_fmode = FAIL_NONE;
    ok("st_blocks eio: clean stat succeeds", rc == 0 && total > 0);

    /* fail the last read -- the indirect block -- and require -EIO */
    g_fmode = FAIL_READ;
    g_fail_at = total;
    g_fcount = 0;
    filsys_set_io(fs, &fault_io);
    rc = filsys_stat_ino(fs, ino, &st);
    g_fmode = FAIL_NONE;
    ok("st_blocks eio: unreadable indirect block -> -EIO", rc == -EIO);

    filsys_close(fs);
    unlink(img);
}

/* The four reproductions from docs/CODE_REVIEW.md, pinned as regressions so
 * the fixes have something to turn green.  Each case makes its own scratch
 * image. */
static void review_regressions(void) {
    /* 1: 2.11BSD dir read output-capacity overflow.  A one-letter name is an
     * 8-byte record, but the old reader sized its output array by size/12+1,
     * so 20 short names wrote past the end.  The fixed iterator counts records
     * first; assert the directory reads back intact (an ASan build traps the
     * regression here). */
    {
        char img[64] = "test_matrix_bsd211_dirs.img";
        unlink(img);
        if (mkfs_image(FILSYS_BSD211, img, 4000, NULL) != 0) { ok("review 1: mkfs", 0); return; }
        filsys_t *fs;
        if (filsys_open(&fs, FILSYS_BSD211, img, 0, 0, 0, 0, NULL)) { ok("review 1: open", 0); unlink(img); return; }
        filsys_mkdir(fs, "/d", 0755, 0, 0);
        char p[8] = "/d/x";
        int created = 0;
        for (int i = 0; i < 20; i++) {
            p[3] = (char)('a' + i);
            if (filsys_create(fs, p, 0644, 0, 0, NULL) == 0)
                created++;
        }
        uint32_t dino;
        int drc = filsys_lookup(fs, "/d", &dino, NULL);
        filsys_iter_t it;
        size_t n = 0;
        if (drc == 0 && (drc = filsys_dir_seek(fs, dino, 0, &it)) == 0) {
            uint32_t eino; const char *name; uint16_t namlen; uint64_t next;
            while (filsys_dir_next(&it, &eino, &name, &namlen, &next) == 1)
                n++;
            filsys_dir_release(&it);
        }
        ok("review 1: 20 short names read back", created == 20 && drc == 0 && n >= 20);
        filsys_close(fs);
        unlink(img);
    }

    /* 2: V6 chmod drops ILARG (silent data corruption) and create(0000) omits
     * IALLOC (the inode reads back as free). */
    {
        char img[64] = "test_matrix_v6_mode.img";
        unlink(img);
        if (mkfs_image(FILSYS_V6, img, 2000, NULL) != 0) { ok("review 2: mkfs", 0); return; }
        filsys_t *fs;
        if (filsys_open(&fs, FILSYS_V6, img, 0, 0, 0, 0, NULL)) { ok("review 2: open", 0); unlink(img); return; }
        enum { BIG = 5000 };
        uint8_t buf[BIG], rb[BIG];
        for (int i = 0; i < BIG; i++) buf[i] = (uint8_t)(i & 0xff);
        filsys_create(fs, "/big", 0644, 0, 0, NULL);
        filsys_write(fs, "/big", buf, BIG, 0);
        filsys_chmod(fs, "/big", 0600);
        ssize_t r = filsys_read(fs, "/big", rb, BIG, 0);
        ok("review 2: chmod preserves ILARG (data unchanged)",
           r == (ssize_t)BIG && memcmp(rb, buf, BIG) == 0);

        uint32_t zino;
        filsys_inode_t zip;
        filsys_create(fs, "/zero", 0000, 0, 0, NULL);
        filsys_lookup(fs, "/zero", &zino, &zip);
        ok("review 2: create(mode 0000) sets IALLOC", zip.mode != 0);
        filsys_close(fs);
        unlink(img);
    }

    /* 3: a failed create (dir_add committed, inode write faulted) must not
     * leave the name dangling on a freed inode for the next ialloc to alias. */
    {
        char img[64] = "test_matrix_v7_dangle.img";
        unlink(img);
        filsys_desc_t d = filsys_getformat(FILSYS_V7);
        if (mkfs_image(FILSYS_V7, img, 2000, NULL) != 0) { ok("review 3: mkfs", 0); return; }
        filsys_t *fs;
        if (filsys_open(&fs, FILSYS_V7, img, 0, 0, 0, 0, NULL)) { ok("review 3: open", 0); unlink(img); return; }
        filsys_create(fs, "/keep", 0644, 0, 0, NULL);
        filsys_link(fs, "/keep", "/slot");
        filsys_unlink(fs, "/slot", 0);            /* free the slot; the inode survives */

        g_fmode = FAIL_WRITE;
        g_fail_at = 0;
        g_fail_off = (off_t)(2 * d.bsize);     /* the i-list block holding ino 2 */
        filsys_set_io(fs, &fault_io);
        int rc = filsys_create(fs, "/new", 0644, 0, 0, NULL);
        g_fmode = FAIL_NONE;
        g_fail_off = -1;
        filsys_set_io(fs, &filsys_io_file);

        uint32_t x;
        filsys_inode_t ip;
        int lrc = filsys_lookup(fs, "/new", &x, &ip);
        ok("review 3: failed create leaves no dangling /new",
           rc != 0 && (lrc != 0 || ip.mode != 0));
        filsys_close(fs);
        unlink(img);
    }

    /* 4: namespace creation validation -- EEXIST on a duplicate name, ENOTDIR
     * when the parent is a regular file, and mkdir refused over an existing
     * name. */
    {
        char img[64] = "test_matrix_v7_ns.img";
        unlink(img);
        if (mkfs_image(FILSYS_V7, img, 2000, NULL) != 0) { ok("review 4: mkfs", 0); return; }
        filsys_t *fs;
        if (filsys_open(&fs, FILSYS_V7, img, 0, 0, 0, 0, NULL)) { ok("review 4: open", 0); unlink(img); return; }
        uint32_t a, b;
        int r1 = filsys_create(fs, "/same", 0644, 0, 0, &a);
        int r2 = filsys_create(fs, "/same", 0644, 0, 0, &b);
        ok("review 4: duplicate create -> -EEXIST", r1 == 0 && r2 == -EEXIST);
        ok("review 4: mkdir over existing name refused",
           filsys_mkdir(fs, "/same", 0755, 0, 0) == -EEXIST);
        filsys_create(fs, "/plain", 0644, 0, 0, &a);
        ok("review 4: create under a regular file -> -ENOTDIR",
           filsys_create(fs, "/plain/child", 0644, 0, 0, &b) == -ENOTDIR);
        filsys_close(fs);
        unlink(img);
    }
}

/* One mutator: setup builds the preconditions with the fault disabled, op is
 * the single mutation driven at each failing boundary, and max_class is the
 * worst failure class its crash/fault prefixes may legitimately produce (never
 * D -- aliasing -- which is the integrity contract). */
typedef struct {
    const char *name;
    void (*setup)(filsys_t *fs);
    int  (*op)(filsys_t *fs);
    filsys_fail_class_t max_class;
} mutator_t;

static void setup_none(filsys_t *fs) { (void)fs; }
static void setup_file(filsys_t *fs) {   /* a 4096-byte (8-block) file exists */
    uint8_t buf[4096];
    memset(buf, 'a', sizeof buf);
    filsys_create(fs, "/f", 0644, 0, 0, NULL);
    filsys_write(fs, "/f", buf, sizeof buf, 0);
}
static void setup_dir(filsys_t *fs) { filsys_mkdir(fs, "/d", 0755, 0, 0); }
/* A file already past its direct blocks, so the append below allocates through
 * an indirect block that is on disk (F1 of docs/comparison.md: the
 * indirect block named a new block before the free list was flushed).  Written
 * 512 bytes at a time up to 90000 bytes, or as far as the edition's file size
 * allows (V1, PDP-7). */
static void setup_bigfile(filsys_t *fs) {
    uint8_t buf[512];
    memset(buf, 'a', sizeof buf);
    filsys_create(fs, "/f", 0644, 0, 0, NULL);
    for (off_t off = 0; off < 90000; off += (off_t)sizeof buf)
        if (filsys_write(fs, "/f", buf, sizeof buf, off) != (ssize_t)sizeof buf)
            break;
}

static int op_create(filsys_t *fs)   { return filsys_create(fs, "/f", 0644, 0, 0, NULL); }
static int op_mkdir(filsys_t *fs)    { return filsys_mkdir(fs, "/d", 0755, 0, 0); }
static int op_mknod(filsys_t *fs)    { return filsys_mknod(fs, "/c", S_IFCHR | 0644, (dev_t)0x0103, 0, 0); }
static int op_write(filsys_t *fs) {
    uint8_t buf[4096];
    memset(buf, 'b', sizeof buf);
    return filsys_write(fs, "/f", buf, sizeof buf, 0);
}
static int op_truncate(filsys_t *fs) { return filsys_truncate(fs, "/f", 0); }
/* cut a file within its last block, which FFS holds as fragments */
static int op_shrink(filsys_t *fs)   { return filsys_truncate(fs, "/f", 100); }
static int op_unlink(filsys_t *fs)   { return filsys_unlink(fs, "/f", 0); }
static int op_rmdir(filsys_t *fs)    { return filsys_rmdir(fs, "/d"); }
static int op_link(filsys_t *fs)     { return filsys_link(fs, "/f", "/g"); }
static int op_symlink(filsys_t *fs)  { return filsys_symlink(fs, "/t", "/lnk"); }
static int op_rename(filsys_t *fs)   { return filsys_rename(fs, "/f", "/g", 0, 0); }
static int op_append(filsys_t *fs) {
    uint8_t buf[2500];
    memset(buf, 'c', sizeof buf);
    filsys_inode_t ip;
    uint32_t ino;
    if (filsys_lookup(fs, "/f", &ino, &ip))
        return -ENOENT;
    return (int)filsys_write(fs, "/f", buf, sizeof buf, (off_t)ip.size);
}

/* rename with a replaced target, and a directory rename -- these exercise the
 * deferred-target-free and the parent-link/".." fixups that the plain
 * file->new-name rename does not reach. */
static void setup_file2(filsys_t *fs) {   /* /f and /g both exist */
    uint8_t buf[4096];
    memset(buf, 'a', sizeof buf);
    filsys_create(fs, "/f", 0644, 0, 0, NULL);
    filsys_write(fs, "/f", buf, sizeof buf, 0);
    filsys_create(fs, "/g", 0644, 0, 0, NULL);
    filsys_write(fs, "/g", buf, sizeof buf, 0);
}
static void setup_dir2(filsys_t *fs) {    /* /d1 and /d2 both exist (empty) */
    filsys_mkdir(fs, "/d1", 0755, 0, 0);
    filsys_mkdir(fs, "/d2", 0755, 0, 0);
}
static int op_rename_over(filsys_t *fs)     { return filsys_rename(fs, "/f", "/g", 0, 0); }
static int op_rename_dir(filsys_t *fs)      { return filsys_rename(fs, "/d", "/e", 0, 0); }
static int op_rename_dir_over(filsys_t *fs) { return filsys_rename(fs, "/d1", "/d2", 0, 0); }

/* Deferred free (hard_remove): /f is created, then unlinked with defer=1 so its
 * inode stays orphaned; the op frees it, driving filsys_free_ino's itrunc /
 * write_inode / ifree sequence through the fault and crash injectors. */
static uint32_t g_open_ino;
static void setup_open_unlink(filsys_t *fs) {
    uint8_t buf[512];
    memset(buf, 'a', sizeof buf);
    filsys_create(fs, "/f", 0644, 0, 0, NULL);
    filsys_write(fs, "/f", buf, sizeof buf, 0);
    filsys_inode_t ip;
    if (filsys_lookup(fs, "/f", &g_open_ino, &ip) == 0)
        filsys_unlink(fs, "/f", 1);   /* defer: leave the inode orphaned */
}
static int op_close_ino(filsys_t *fs) { return filsys_free_ino(fs, g_open_ino); }

/* Fail the 1st, 2nd, ... read/write of a single mutator and require, after every
 * injected failure: no aliasing (dup==0) and a salvage-recoverable filesystem
 * (fsck -s then errors==0).  The loop stops once an injection point does fewer
 * I/O ops than the fail index (i.e. the failure was never reached). */
static void fault_mutator(const struct fmt *f, const mutator_t *mut,
                          fail_mode_e mode, const char *label) {
    for (int n = 0; ; n++) {
        char img[64], what[128];
        snprintf(img, sizeof img, "test_matrix_%s_fault.img", f->name);
        unlink(img);
        filsys_instr_reset(0);          /* disabled across mkfs (makefree bulk-bfrees) */
        if (mkfs_image(f->edition, img, f->blocks, NULL) != 0) { ok("fault mkfs", 0); unlink(img); return; }

        filsys_t *fs;
        if (filsys_open(&fs, f->edition, img, 0, 0, 0, 0, NULL)) {
            ok("fault open", 0); unlink(img); return;
        }
        filsys_set_io(fs, &fault_io);
        filsys_instr_reset(f->nblk);    /* track the mutations under test */
        mut->setup(fs);                 /* fault disabled */

        /* n == 0 is the success path: no injected failure, and the result must
         * be clean (class A).  n >= 1 injects a failure at the n-th I/O and
         * bounds the result by the mutator's permitted class.  Without the
         * n == 0 pass, classify_image() would only ever see images left by a
         * *failed* operation and a success-path aliasing defect would pass. */
        filsys_fail_class_t bound = (n == 0) ? FILSYS_CK_A : mut->max_class;
        if (n == 0) {
            g_fmode = FAIL_NONE;
            g_fail_at = 0;
        } else {
            g_fmode = mode;
            g_fail_at = n;
        }
        g_fcount = 0;
        (void)mut->op(fs);
        int reached = g_fcount;         /* reads/writes the op performed */
        g_fmode = FAIL_NONE;
        filsys_close(fs);

        filsys_fail_class_t cls = classify_image(f->edition, img);
        int class_ok = cls <= bound;
        int recov_ok = fsck_recover_clean(f->name, img);
        int instr_ok = filsys_instr_violations() == 0;
        if (n == 0)
            snprintf(what, sizeof what, "%s %s success", f->name, mut->name);
        else
            snprintf(what, sizeof what, "%s %s fail-%s-%d", f->name, mut->name, label, n);
        if (!class_ok)
            snprintf(what + strlen(what), sizeof what - strlen(what), " [class %c]", "ACBD"[cls]);
        if (!recov_ok)
            snprintf(what + strlen(what), sizeof what - strlen(what), " [recover]");
        if (!instr_ok)
            snprintf(what + strlen(what), sizeof what - strlen(what), " [instrument]");
        ok(what, class_ok && recov_ok && instr_ok);
        unlink(img);

        if (n > 0 && reached < n)       /* failure never reached: done */
            return;
    }
}

/* ---- test selection (developer iteration) --------------------------------
 *
 * The full soak (fault injection + crash-prefix enumeration + property
 * sequences) is minutes across every edition; iterating on one mutator is
 * painful.  Two env vars narrow it without a rebuild:
 *
 *   FILSYS_ONLY=crash|fault|property   run just that slow phase (skip the fast
 *                                      gate and the other phases)
 *   FILSYS_MUT=<substring>             within fault/crash, keep only mutators
 *                                      whose name contains the substring
 *
 * e.g. FILSYS_ONLY=crash FILSYS_MUT=rename runs only the crash-prefix
 * enumeration of the rename family. */
static const char *g_only;      /* FILSYS_ONLY */
static const char *g_mut;       /* FILSYS_MUT */
static int mut_selected(const char *name) {
    return !g_mut || strstr(name, g_mut) != NULL;
}

static void fault_test(void) {
    static const mutator_t mut[] = {
        { "create",   setup_none, op_create,   FILSYS_CK_B },
        { "mkdir",    setup_none, op_mkdir,    FILSYS_CK_B },
        { "mknod",    setup_none, op_mknod,    FILSYS_CK_B },
        { "write",    setup_file, op_write,    FILSYS_CK_B },
        { "append_indirect", setup_bigfile, op_append, FILSYS_CK_B },
        { "truncate", setup_file, op_truncate, FILSYS_CK_B },
        { "shrink",   setup_file, op_shrink,   FILSYS_CK_B },
        { "shrink_indirect", setup_bigfile, op_shrink, FILSYS_CK_B },
        { "unlink",   setup_file, op_unlink,   FILSYS_CK_B },
        { "rmdir",    setup_dir,  op_rmdir,    FILSYS_CK_B },
        { "link",     setup_file, op_link,     FILSYS_CK_B },
        { "symlink",  setup_none, op_symlink,  FILSYS_CK_B },
        { "rename",   setup_file, op_rename,   FILSYS_CK_B },  /* rollback may orphan the source */
        { "rename_over",     setup_file2, op_rename_over,     FILSYS_CK_B },
        { "rename_dir",      setup_dir,   op_rename_dir,      FILSYS_CK_C },
        { "rename_dir_over", setup_dir2,  op_rename_dir_over, FILSYS_CK_B },
        { "close_ino",       setup_open_unlink, op_close_ino, FILSYS_CK_B },
    };
    static const struct { fail_mode_e mode; const char *label; } modes[] = {
        { FAIL_WRITE, "write" },
        { FAIL_READ,  "read"  },
    };

    for (size_t i = 0; ; i++) {
        struct fmt f;
        int frc = fmt_at(i, &f);
        if (!frc)
            break;
        if (frc < 0 || f.nowrite)
            continue;
        for (size_t m = 0; m < sizeof mut / sizeof mut[0]; m++)
            if (mut_selected(mut[m].name))
                for (size_t mo = 0; mo < sizeof modes / sizeof modes[0]; mo++)
                    fault_mutator(&f, &mut[m], modes[mo].mode, modes[mo].label);
    }
}

/* ---- crash-prefix enumeration (soft updates) ----------------------------
 *
 * The fault-injection suite above samples the crash space (one injected EIO at
 * a time, with the mutation's error handling free to unwind): that proves the
 * *process-error* boundary.  The host-crash boundary is different -- the
 * process simply dies, so no error handling runs, and the on-disk state is
 * exactly the prefix of the write sequence that landed before the crash.
 *
 * A bounded mutation is only ~8-12 writes, so every prefix is enumerable: run
 * the op once cleanly to learn its write count W, then re-run it for each
 * k = 0..W, killing the process after k writes (longjmp out of the write
 * transport, before write k+1 lands).  Each image must be alias-free (dup==0,
 * soft-updates rule 2) and fsck-salvageable back to clean (rule 3 leaves only
 * recoverable leaks).  Complete over the operation, not a sample of it.
 *
 * The longjmp is a hard crash, so the mutation's error handling never runs and
 * any allocation still in flight (dir_add / dir_remove's block buffer) is
 * abandoned -- that is the point, but it means this phase must run under ASan
 * with leak detection OFF (ASAN_OPTIONS=detect_leaks=0): LSan would report the
 * abandoned buffers as leaks when they are crash artifacts, not library bugs. */

static jmp_buf g_crash_jmp;
static int g_crash_at;      /* crash before this 1-based write (0 = never) */
static int g_crash_count;   /* writes seen since (re)arm */

static int crash_read(filsys_edition_t *fs, void *buf, size_t n, off_t off) {
    return filsys_io_file.read(fs, buf, n, off);
}
static int crash_write(filsys_edition_t *fs, const void *buf, size_t n, off_t off) {
    g_crash_count++;
    if (g_crash_at > 0 && g_crash_count == g_crash_at)
        longjmp(g_crash_jmp, 1);   /* crash: this write never lands */
    return filsys_io_file.write(fs, buf, n, off);
}
static const filsys_io_t crash_io = { crash_read, crash_write, NULL, NULL };

/* Closing after a crash must not flush: close clears s_fmod and re-writes the
 * superblock, which would stamp the in-memory (post-op) state over the crashed
 * image and mask the crash.  Swap to a discard transport first. */
static int discard_write(filsys_edition_t *fs, const void *buf, size_t n, off_t off) {
    (void)fs; (void)buf; (void)n; (void)off;
    return 0;
}
static const filsys_io_t discard_io = { crash_read, discard_write, NULL, NULL };

static void crash_mutator(const struct fmt *f, const mutator_t *mut) {
    char img[64], what[128];
    filsys_t *fs;

    /* learn the op's write count W on a clean run */
    snprintf(img, sizeof img, "test_matrix_%s_crash.img", f->name);
    unlink(img);
    filsys_instr_reset(0);          /* disabled across mkfs */
    if (mkfs_image(f->edition, img, f->blocks, NULL) != 0) { ok("crash mkfs", 0); unlink(img); return; }
    if (filsys_open(&fs, f->edition, img, 0, 0, 0, 0, NULL)) {
        ok("crash open", 0); unlink(img); return;
    }
    filsys_set_io(fs, &crash_io);
    g_crash_at = 0;
    mut->setup(fs);
    g_crash_count = 0;
    (void)mut->op(fs);
    int W = g_crash_count;
    filsys_close(fs);
    /* This fault-disabled run is the success path and must be class A.  The
     * k == 0..W prefixes below are crash states, which may leak within the
     * mutator's bound; only this clean close is required to be A. */
    filsys_fail_class_t run_cls = classify_image(f->edition, img);
    snprintf(what, sizeof what, "%s %s success", f->name, mut->name);
    if (run_cls != FILSYS_CK_A)
        snprintf(what + strlen(what), sizeof what - strlen(what), " [class %c]", "ACBD"[run_cls]);
    ok(what, run_cls == FILSYS_CK_A);
    unlink(img);
    if (W == 0)
        return;

    /* enumerate every prefix k = 0..W */
    for (int k = 0; k <= W; k++) {
        unlink(img);
        filsys_instr_reset(0);          /* disabled across mkfs */
        if (mkfs_image(f->edition, img, f->blocks, NULL) != 0) { ok("crash mkfs", 0); unlink(img); return; }
        if (filsys_open(&fs, f->edition, img, 0, 0, 0, 0, NULL)) {
            ok("crash open", 0); unlink(img); return;
        }
        filsys_set_io(fs, &crash_io);
        filsys_instr_reset(f->nblk);    /* track the mutations under test */
        g_crash_at = 0;
        mut->setup(fs);
        g_crash_count = 0;
        g_crash_at = k + 1;
        if (setjmp(g_crash_jmp) == 0)
            (void)mut->op(fs);   /* longjmps out on write k+1 (k < W) */
        filsys_set_io(fs, &discard_io);   /* close without flushing */
        filsys_close(fs);

        filsys_fail_class_t cls = classify_image(f->edition, img);
        int class_ok = cls <= mut->max_class;
        int recov_ok = fsck_recover_clean(f->name, img);
        int instr_ok = filsys_instr_violations() == 0;
        snprintf(what, sizeof what, "%s %s crash-prefix-%d", f->name, mut->name, k);
        if (!class_ok)
            snprintf(what + strlen(what), sizeof what - strlen(what), " [class %c]", "ACBD"[cls]);
        if (!recov_ok)
            snprintf(what + strlen(what), sizeof what - strlen(what), " [recover]");
        if (!instr_ok)
            snprintf(what + strlen(what), sizeof what - strlen(what), " [instrument]");
        ok(what, class_ok && recov_ok && instr_ok);
        unlink(img);
    }
}

static void crash_prefix_test(void) {
    /* mkdir is deliberately absent: its crash prefixes orphan the new directory
     * (the inode and . / .. are written before the parent entry, per rule 1),
     * and fsck cannot auto-repair an orphan *directory* without a lost+found
     * phase.  That is a limit of the format -- V7 mkdir is non-atomic, and the
     * original relied on `sync` before halt -- not an aliasing defect: dup==0
     * still holds at every prefix.  mkdir's *error* path (where the rollback
     * runs) is covered by fault_test below. */
    static const mutator_t mut[] = {
        { "create",   setup_none, op_create,   FILSYS_CK_B },
        { "write",    setup_file, op_write,    FILSYS_CK_B },
        { "append_indirect", setup_bigfile, op_append, FILSYS_CK_B },
        { "truncate", setup_file, op_truncate, FILSYS_CK_B },
        { "shrink",   setup_file, op_shrink,   FILSYS_CK_B },
        { "shrink_indirect", setup_bigfile, op_shrink, FILSYS_CK_B },
        { "unlink",   setup_file, op_unlink,   FILSYS_CK_B },
        { "rmdir",    setup_dir,  op_rmdir,    FILSYS_CK_B },
        { "link",     setup_file, op_link,     FILSYS_CK_B },
        { "symlink",  setup_none, op_symlink,  FILSYS_CK_B },
        { "rename",   setup_file, op_rename,   FILSYS_CK_B },  /* rollback may orphan the source */
        { "rename_over",     setup_file2, op_rename_over,     FILSYS_CK_B },
        { "rename_dir",      setup_dir,   op_rename_dir,      FILSYS_CK_C },
        { "rename_dir_over", setup_dir2,  op_rename_dir_over, FILSYS_CK_B },
        { "close_ino", setup_open_unlink, op_close_ino, FILSYS_CK_B },
    };
    for (size_t i = 0; ; i++) {
        struct fmt f;
        int frc = fmt_at(i, &f);
        if (!frc)
            break;
        if (frc < 0 || f.nowrite)
            continue;
        for (size_t m = 0; m < sizeof mut / sizeof mut[0]; m++)
            if (mut_selected(mut[m].name))
                crash_mutator(&f, &mut[m]);
    }
}

/* ---- property-based operation sequences ----------------------------------
 *
 * The matrix above is hand-written, which by construction only finds bugs
 * someone thought to write a case for.  This drives *random* operation
 * histories against the library and a tiny in-memory model, then checks two
 * invariants after the dust settles: the image is fsck-clean, and every file
 * the model thinks exists has the size it should.  A deterministic PRNG keeps
 * the whole thing reproducible. */

static uint64_t g_prng;
static uint32_t prng_next(void) {
    g_prng ^= g_prng >> 12;
    g_prng ^= g_prng << 25;
    g_prng ^= g_prng >> 27;
    return (uint32_t)((g_prng * 0x2545F4914F6CDD1DULL) >> 32);
}

enum { NMODEL = 8, PROP_STEPS = 128 };
static uint64_t g_model[NMODEL];   /* file size; ~0ULL = absent */

static void property_sequences(void) {
    static const char *names[] = { "/a", "/b", "/c", "/d", "/e", "/f", "/g", "/h" };
    for (size_t i = 0; ; i++) {
        struct fmt f;
        int frc = fmt_at(i, &f);
        if (!frc)
            break;
        if (frc < 0 || f.nowrite)
            continue;
        char img[64], what[128];
        snprintf(img, sizeof img, "test_matrix_%s_prop.img", f.name);
        unlink(img);
        filsys_instr_reset(0);          /* disabled across mkfs */
        if (mkfs_image(f.edition, img, f.blocks, NULL) != 0) { ok("prop mkfs", 0); unlink(img); continue; }
        filsys_t *fs;
        if (filsys_open(&fs, f.edition, img, 0, 0, 0, 0, NULL)) {
            ok("prop open", 0); unlink(img); continue;
        }
        filsys_instr_reset(f.nblk);     /* track the mutations under test */
        for (int j = 0; j < NMODEL; j++)
            g_model[j] = ~0ULL;
        /* Prologue: guarantee a couple of sized files exist before the walk, so
         * inode_destroy's block-freeing path is reached — the uniform op-mix
         * otherwise under-reaches it (unlink removes only zero-length files).
         * Writing one block past the direct capacity forces the large-file /
         * indirect path, so the indirect subtree free is exercised too. */
        {
            uint64_t psz = f.direct + f.bsize;
            uint8_t *big = malloc((size_t)psz);
            if (big) {
                memset(big, 'a', (size_t)psz);
                for (int p = 0; p < 2; p++) {
                    filsys_create(fs, names[p], 0644, 0, 0, NULL);
                    if (filsys_write(fs, names[p], big, (size_t)psz, 0) == (ssize_t)psz)
                        g_model[p] = psz;
                }
                free(big);
            }
        }
        g_prng = 0x9e3779b97f4a7c15ULL;
        filsys_fail_class_t worst = FILSYS_CK_A;

        for (int step = 0; step < PROP_STEPS; step++) {
            int slot = (int)(prng_next() % NMODEL);
            const char *nm = names[slot];
            int op = (int)(prng_next() % 5);
            uint64_t sz = (uint64_t)(prng_next() % 6) * 512;   /* 0..2560 */
            int rc = 0;
            uint8_t buf[512];
            memset(buf, 'a' + slot, sizeof buf);

            switch (op) {
            case 0:  /* create if absent, else overwrite block 0 */
                if (g_model[slot] == ~0ULL) {
                    rc = filsys_create(fs, nm, 0644, 0, 0, NULL);
                    if (rc == 0) g_model[slot] = 0;
                } else {
                    rc = filsys_write(fs, nm, buf, sizeof buf, 0);
                    if (g_model[slot] == 0 && rc == (int)sizeof buf)
                        g_model[slot] = sizeof buf;
                }
                break;
            case 1:  /* truncate to a new size */
                if (g_model[slot] != ~0ULL) {
                    rc = filsys_truncate(fs, nm, (off_t)sz);
                    if (rc == 0) g_model[slot] = sz;
                }
                break;
            case 2:  /* unlink — prefer a sized file so blocks are actually freed */
            {
                int s = slot;
                if (g_model[slot] == ~0ULL || g_model[slot] == 0)
                    for (int j = 1; j < NMODEL; j++) {
                        int k = (slot + j) % NMODEL;
                        if (g_model[k] != ~0ULL && g_model[k] > 0) { s = k; break; }
                    }
                if (g_model[s] != ~0ULL) {
                    rc = filsys_unlink(fs, names[s], 0);
                    if (rc == 0) g_model[s] = ~0ULL;
                }
                break;
            }
            case 3:  /* append one block past the current size */
                if (g_model[slot] != ~0ULL) {
                    rc = filsys_write(fs, nm, buf, sizeof buf, (off_t)g_model[slot]);
                    if (rc == (int)sizeof buf) g_model[slot] += sizeof buf;
                }
                break;
            case 4:  /* overwrite the whole current size */
                if (g_model[slot] != ~0ULL && g_model[slot] > 0) {
                    size_t n = (size_t)(g_model[slot] < 4096 ? g_model[slot] : 4096);
                    uint8_t *big = malloc(n ? n : 1);
                    memset(big, 'a' + slot, n);
                    rc = filsys_write(fs, nm, big, n, 0);
                    free(big);
                }
                break;
            }
            (void)rc;

            /* Close and reopen every 32 steps: a fresh open re-reads the
             * on-disk state, so a defect is attributed to this window and its
             * class is folded into `worst` as we go. */
            if ((step + 1) % 32 == 0 && step + 1 < PROP_STEPS) {
                filsys_close(fs);
                filsys_fail_class_t w = classify_image(f.edition, img);
                if (w > worst)
                    worst = w;
                if (filsys_open(&fs, f.edition, img, 0, 0, 0, 0, NULL) != 0) {
                    ok("prop reopen", 0);
                    fs = NULL;
                    break;
                }
            }
        }
        if (fs)
            filsys_close(fs);   /* flush the superblock, then check */

        /* Authoritative verdict on the closed image, not the live handle. */
        filsys_fail_class_t final_cls = classify_image(f.edition, img);
        if (final_cls > worst)
            worst = final_cls;

        int clean = worst == FILSYS_CK_A;
        /* every surviving file must read back at the modelled size */
        int sizes_ok = 1;
        filsys_t *r;
        if (filsys_open(&r, f.edition, img, 1, 0, 0, 0, NULL) == 0) {
            for (int j = 0; j < NMODEL && sizes_ok; j++) {
                filsys_inode_t ip;
                uint32_t ino;
                if (g_model[j] == ~0ULL)
                    continue;
                if (filsys_lookup(r, names[j], &ino, &ip) != 0 ||
                    (uint64_t)ip.size != g_model[j])
                    sizes_ok = 0;
            }
            filsys_close(r);
        } else
            sizes_ok = 0;

        int instr_ok = filsys_instr_violations() == 0;
        snprintf(what, sizeof what, "%s property-sequences (worst class %c)",
                 f.name, "ACBD"[worst]);
        if (!instr_ok)
            snprintf(what + strlen(what), sizeof what - strlen(what), " [instrument]");
        ok(what, clean && sizes_ok && instr_ok);
        unlink(img);
    }
}

/* Rename semantics: the POSIX type rules and the no-cycle rule.  Deterministic
 * (no fault injection): each rejected operation must return the right errno and
 * leave the filesystem clean.  The cycle rule walks ".." entries, which the
 * PDP-7 backend synthesizes (always pointing at the root, since a real PDP-7
 * directory stores no parent link), so that one check is skipped there. */
static void rename_semantics(void) {
    for (size_t i = 0; ; i++) {
        struct fmt f;
        int frc = fmt_at(i, &f);
        if (!frc)
            break;
        if (frc < 0 || f.nowrite)
            continue;
        char img[64], what[128];
        snprintf(img, sizeof img, "test_matrix_%s_ren.img", f.name);
        unlink(img);
        if (mkfs_image(f.edition, img, f.blocks, NULL) != 0) { ok("rename mkfs", 0); unlink(img); continue; }

        filsys_t *fs;
        if (filsys_open(&fs, f.edition, img, 0, 0, 0, 0, NULL)) {
            ok("rename open", 0); unlink(img); continue;
        }

        filsys_create(fs, "/f", 0644, 0, 0, NULL);
        filsys_mkdir(fs, "/d", 0755, 0, 0);

        snprintf(what, sizeof what, "%s rename file->dir EISDIR", f.name);
        ok(what, filsys_rename(fs, "/f", "/d", 0, 0) == -EISDIR);
        snprintf(what, sizeof what, "%s rename dir->file ENOTDIR", f.name);
        ok(what, filsys_rename(fs, "/d", "/f", 0, 0) == -ENOTDIR);

        if (f.edition == FILSYS_PDP7)
            skip_for(f.name, "rename into own subtree", "directories store no parent link");
        if (f.edition != FILSYS_PDP7) {
            filsys_mkdir(fs, "/a", 0755, 0, 0);
            filsys_mkdir(fs, "/a/b", 0755, 0, 0);
            snprintf(what, sizeof what, "%s rename dir->descendant EINVAL", f.name);
            ok(what, filsys_rename(fs, "/a", "/a/b/c", 0, 0) == -EINVAL);
            /* The cycle check must run before any target removal: an existing
             * target inside the source subtree is left untouched. */
            filsys_create(fs, "/a/b/t", 0644, 0, 0, NULL);
            uint32_t tino; filsys_inode_t tip;
            snprintf(what, sizeof what, "%s rename dir->descendant keeps target", f.name);
            ok(what, filsys_rename(fs, "/a", "/a/b/t", 0, 0) == -EINVAL &&
                      filsys_lookup(fs, "/a/b/t", &tino, &tip) == 0);
        }

        filsys_close(fs);
        snprintf(what, sizeof what, "%s rename rejected clean", f.name);
        ok(what, fsck_is_clean(f.name, img));
        unlink(img);
    }
}

/* Historical Unix lets the superuser hard-link a directory, so a directory can
 * have several names.  The library must honor that: rmdir of one name only drops
 * a link, it frees the directory when the last name goes away; and a directory
 * must never be linked into its own subtree (a cycle).  PDP-7 is skipped -- its
 * directories store no parent link and its nlink is synthesized. */
static void dir_link_semantics(void) {
    for (size_t i = 0; ; i++) {
        struct fmt f;
        int frc = fmt_at(i, &f);
        if (!frc)
            break;
        if (frc < 0 || f.nowrite)
            continue;
        if (f.edition == FILSYS_PDP7) {
            skip_for(f.name, "directory hard links",
                     "directories store no parent link, and nlink is synthesized");
            continue;
        }
        char img[64], what[128];
        snprintf(img, sizeof img, "test_matrix_%s_dirlink.img", f.name);
        unlink(img);
        if (mkfs_image(f.edition, img, f.blocks, NULL) != 0) { ok("dirlink mkfs", 0); unlink(img); continue; }

        filsys_t *fs;
        if (filsys_open(&fs, f.edition, img, 0, 0, 0, 0, NULL)) {
            ok("dirlink open", 0); unlink(img); continue;
        }

        /* hard-link a directory, then remove one name at a time */
        filsys_mkdir(fs, "/d", 0755, 0, 0);
        snprintf(what, sizeof what, "%s link dir", f.name);
        ok(what, filsys_link(fs, "/d", "/e") == 0);
        uint32_t dino = 0, eino = 0;
        filsys_inode_t dip, eip;
        snprintf(what, sizeof what, "%s dir link same inode", f.name);
        ok(what, filsys_lookup(fs, "/d", &dino, &dip) == 0 &&
                  filsys_lookup(fs, "/e", &eino, &eip) == 0 && dino == eino);

        snprintf(what, sizeof what, "%s rmdir one link keeps the other", f.name);
        ok(what, filsys_rmdir(fs, "/d") == 0 && filsys_lookup(fs, "/e", &eino, &eip) == 0);

        snprintf(what, sizeof what, "%s rmdir last link frees it", f.name);
        ok(what, filsys_rmdir(fs, "/e") == 0 && filsys_lookup(fs, "/e", &eino, &eip) != 0);

        /* a directory may not be linked into its own subtree */
        filsys_mkdir(fs, "/a", 0755, 0, 0);
        filsys_mkdir(fs, "/a/b", 0755, 0, 0);
        snprintf(what, sizeof what, "%s link dir into descendant EINVAL", f.name);
        ok(what, filsys_link(fs, "/a", "/a/b/c") == -EINVAL);

        filsys_close(fs);
        snprintf(what, sizeof what, "%s dir-link clean", f.name);
        ok(what, fsck_is_clean(f.name, img));
        unlink(img);
    }
}

/* Durability loss: a successful shrink whose free-list flush never reaches disk
 * must not alias.  Write a large (multi-chain-reload) file, snapshot the
 * superblock, shrink it, splice the old superblock back (the shrink's bfree
 * flush "never happened"), and require: no aliasing (dup==0 -- the freed blocks
 * are "used but unreferenced", a leak), salvage recovers (errors==0), and the
 * retained half is byte-exact (data integrity, which metadata-only checks miss).
 * Free-list formats keep their cache in block 1; V1's bitmap and PDP-7's
 * free-list head are skipped here. */
static void durability_test(void) {
    for (size_t i = 0; ; i++) {
        struct fmt f;
        int frc = fmt_at(i, &f);
        if (!frc)
            break;
        if (frc < 0 || f.nowrite)
            continue;
        if (f.edition == FILSYS_V1 || f.edition == FILSYS_PDP7) {
            skip_for(f.name, "shrink with a lost free-list write",
                     "no free-block cache in the superblock block");
            continue;
        }

        filsys_desc_t desc = filsys_getformat(f.edition);
        uint32_t bsize = desc.bsize;

        char img[64], sb[64], what[128];
        snprintf(img, sizeof img, "test_matrix_%s_dur.img", f.name);
        snprintf(sb,  sizeof sb,  "test_matrix_%s_dur.sb",  f.name);
        unlink(img); unlink(sb);
        if (mkfs_image(f.edition, img, f.blocks, NULL) != 0) { ok("dur mkfs", 0); unlink(img); continue; }

        filsys_t *fs;
        if (filsys_open(&fs, f.edition, img, 0, 0, 0, 0, NULL)) {
            ok("dur open", 0); unlink(img); unlink(sb); continue;
        }

        size_t full = bsize * 1000, half = full / 2;   /* multi-reload, then shrink */
        uint8_t *buf = malloc(full);
        for (size_t k = 0; k < full; k++)
            buf[k] = (uint8_t)(k % 251);
        filsys_create(fs, "/big", 0644, 0, 0, NULL);
        if (filsys_write(fs, "/big", buf, full, 0) != (int)full) {
            ok("dur write", 0); free(buf); filsys_close(fs); unlink(img); unlink(sb); continue;
        }

        /* snapshot the superblock AFTER the write, BEFORE the shrink */
        if (copy_at(img, (off_t)bsize, sb, 0, bsize) != 0) { ok("dur snapshot", 0); free(buf); filsys_close(fs); unlink(img); unlink(sb); continue; }

        filsys_truncate(fs, "/big", (off_t)half);   /* itrunc: inode write before bfree */
        filsys_close(fs);

        /* the shrink's free-list flush never landed: splice the snapshot back */
        if (copy_at(sb, 0, img, (off_t)bsize, bsize) != 0) { ok("dur splice", 0); free(buf); unlink(img); unlink(sb); continue; }

        int dup_ok  = fsck_dup_zero(f.name, img);     /* no aliasing */
        int salv_ok = fsck_recover_clean(f.name, img); /* salvage -> clean */
        int data_ok = 0;                              /* retained half intact */
        filsys_t *r;
        if (filsys_open(&r, f.edition, img, 0, 0, 0, 0, NULL) == 0) {
            uint8_t *back = malloc(half);
            data_ok = filsys_read(r, "/big", back, half, 0) == (int)half &&
                      memcmp(buf, back, half) == 0;
            free(back);
            filsys_close(r);
        }
        snprintf(what, sizeof what, "%s durability", f.name);
        ok(what, dup_ok && salv_ok && data_ok);
        free(buf);
        unlink(img); unlink(sb);
    }
}

/* What findfs names each edition in its first-line report.  A few editions share
 * their on-disk superblock with another, so findfs reports the family rather than
 * the specific edition: System III's is 32V-shaped (no s_magic, 4-byte aligned),
 * and SVR4 adds only s_state to the SVR2 superblock.  (2.9BSD and 2.11BSD share
 * a superblock too, but findfs tells them apart by reading the root directory's
 * entry format -- see bsd211_root_dir.) */
static const char *findfs_name(int edition) {
    switch (edition) {
    case FILSYS_PDP7:     return "PDP-7";
    case FILSYS_V1:       return "v1";
    case FILSYS_V6:       return "v6";
    case FILSYS_V7:       return "v7";
    case FILSYS_32V:      return "32V";
    case FILSYS_COHERENT: return "Coherent";
    case FILSYS_XENIX:    return "Xenix";
    case FILSYS_BSD41:    return "3BSD";
    case FILSYS_BSD29:    return "2.9BSD";
    case FILSYS_BSD211:   return "2.11BSD";
    case FILSYS_SYSIII:   return "32V";
    case FILSYS_SVR2:     return "sysvr2";
    case FILSYS_SVR4:     return "sysvr4";
    case FILSYS_V8:       return "v8";
    case FILSYS_V9:       return "v9";
    case FILSYS_V10:      return "v10";
    case FILSYS_UFS1:     return "UFS1";
    case FILSYS_UFS2:     return "UFS2";
    default:              return NULL;
    }
}

/* findfs self-detection: for each edition, mkfs an image and require findfs's
 * *first* line to be that edition's validated hit at offset 0 -- not a rejected
 * near-miss (a 1K-block fs's own bytes also parse as a 512-byte near-miss at
 * byte 512, which must not print first). */
static void findfs_self_detect(void) {
    for (size_t i = 0; ; i++) {
        struct fmt f;
        int frc = fmt_at(i, &f);
        if (!frc)
            break;
        if (frc < 0)
            continue;
        if (f.noprobe) {
            skip_for(f.name, "findfs self-detect", "findfs does not probe for it yet");
            continue;
        }
        const char *want = findfs_name(f.edition);
        char img[64], cmd[512], what[128];
        snprintf(img, sizeof img, "test_matrix_%s_find.img", f.name);
        unlink(img);
        if (mkfs_image(f.edition, img, f.blocks, NULL) != 0) { ok("findfs mkfs", 0); unlink(img); continue; }

        snprintf(cmd, sizeof cmd, "./findfs.filsys %s", img);
        const char *says = tool_says(cmd);
        static char line[256];
        int len = (int)strcspn(says, "\n");
        snprintf(line, sizeof line, "%.*s", len, says);

        int at_zero = strstr(line, "block 0") || strstr(line, "byte 0");
        int validated = (strstr(line, "chain ok") || strstr(line, "bitmap free list")) &&
                        !strstr(line, "REJECTED");
        int named = want && strstr(line, want);
        snprintf(what, sizeof what, "%s findfs self-detect", f.name);
        ok(what, at_zero && validated && named);
        unlink(img);
    }
}

static int tool_out(const char *cmd, char *out, size_t n);

/* The edition filsys_detect names for img at offset 0, or -1. */
static int detected_edition(const char *img) {
    int fd = open(img, O_RDONLY);
    uint64_t size = 0;
    filsys_detect_t det;
    const char *why = NULL;
    int ed = -1;
    if (fd >= 0 && filsys_dev_size(fd, &size) == 0 &&
        filsys_detect(&det, fd, 0, size, -1, &why) == 0)
        ed = det.edition;
    if (fd >= 0)
        close(fd);
    return ed;
}

/* Set word k of the PDP-7 root inode on a fresh PDP-7 image. */
static int p7_set_root_word(const char *img, int k, uint32_t v) {
    filsys_desc_t desc = filsys_getformat(FILSYS_PDP7);
    uint32_t bb = desc.word->block_bytes;
    uint8_t blk[P7_MAXBLOCKBYTES];
    off_t at = (off_t)p7_itod(P7_ROOTINO) * bb;
    int fd = open(img, O_RDWR);
    int rc = fd >= 0 && pread(fd, blk, bb, at) == (ssize_t)bb ? 0 : -1;
    if (rc == 0) {
        desc.word->put(blk, p7_itoo(P7_ROOTINO) + (uint32_t)k, v);
        rc = pwrite(fd, blk, bb, at) == (ssize_t)bb ? 0 : -1;
    }
    if (fd >= 0)
        close(fd);
    return rc;
}

/* A V7 disk was named PDP-7 after ordinary use: the PDP-7 probe also tries
 * a second RB09 surface, and its root test was two flag bits, which a
 * quarter of random data passes.  A filesystem on surface 1 is at its own
 * offset, not at 0, and a root inode must be a directory's in full. */
static void pdp7_misdetect_tests(void) {
    filsys_desc_t desc = filsys_getformat(FILSYS_PDP7);
    uint64_t surf = (uint64_t)P7_NBLOCKS * desc.word->block_bytes;
    const char *v7 = "test_matrix_p7s1.img", *p7 = "test_matrix_p7root.img";
    unlink(v7);
    unlink(p7);

    /* A V7 filesystem, and past its end a PDP-7 surface where the
     * probe's surface 1 lies. */
    int built = mkfs_image(FILSYS_V7, v7, 4000, NULL) == 0 &&
                mkfs_image(FILSYS_PDP7, p7, 0, NULL) == 0;
    ok("pdp7 misdetect: images made", built);
    if (built) {
        uint8_t *buf = malloc((size_t)surf);
        int in = open(p7, O_RDONLY), out = open(v7, O_RDWR);
        int copied = buf && in >= 0 && out >= 0 &&
                     pread(in, buf, (size_t)surf, 0) == (ssize_t)surf &&
                     pwrite(out, buf, (size_t)surf, (off_t)surf) == (ssize_t)surf;
        if (in >= 0) close(in);
        if (out >= 0) close(out);
        free(buf);
        ok("pdp7 misdetect: a PDP-7 surface 1 does not name the disk at 0",
           copied && detected_edition(v7) == FILSYS_V7);
        char cmd[256], out_s[4096];
        snprintf(cmd, sizeof cmd, "./findfs.filsys %s 2>&1", v7);
        tool_out(cmd, out_s, sizeof out_s);
        snprintf(cmd, sizeof cmd, "@ byte %llu  PDP-7", (unsigned long long)surf);
        ok("pdp7 misdetect: findfs still finds it at its own offset",
           strstr(out_s, cmd) != NULL);
    }

    /* The root inode keeps IUSED|IDIR but is not a directory's. */
    struct { const char *what; int word; uint32_t v; } bad[] = {
        { "a root with no link", 9, 0 },
        { "a root of 3 words", 10, 3 },
        { "a root with no block", 1, 0 },
        { "a root block in the i-list", 1, 5 },
        { "a special root", 0, P7_IUSED | P7_IDIR | P7_ISPEC },
    };
    ok("pdp7 misdetect: a fresh PDP-7 is detected",
       built && detected_edition(p7) == FILSYS_PDP7);
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        char what[128];
        snprintf(what, sizeof what, "pdp7 misdetect: %s is not PDP-7", bad[i].what);
        unlink(p7);
        ok(what, mkfs_image(FILSYS_PDP7, p7, 0, NULL) == 0 &&
                 p7_set_root_word(p7, bad[i].word, bad[i].v) == 0 &&
                 detected_edition(p7) != FILSYS_PDP7);
    }
    unlink(v7);
    unlink(p7);
}

/* V8-family bitmap free-space forms: drive the in-superblock and
 * out-of-superblock bitmaps through write/read/truncate/fsck, the same cycle
 * run() drives for the free-list forms.  This pins the bitmap allocator's
 * balloc/bfree and the bigmap's tail-metadata exclusion (data_end). */
static void bitmap_roundtrip(void) {
    static const struct {
        const char *name;
        int edition;
        uint32_t blocksize;
        int freemap;
    } forms[] = {
        { "v8",  FILSYS_V8,  4096, FILSYS_FREEMAP_BITMAP },
        { "v9",  FILSYS_V9,  8192, FILSYS_FREEMAP_BITMAP },
        { "v10", FILSYS_V10, 4096, FILSYS_FREEMAP_BITMAP },
        { "v10", FILSYS_V10, 4096, FILSYS_FREEMAP_BIGMAP },
    };
    for (size_t i = 0; i < sizeof forms / sizeof forms[0]; i++) {
        char img[64], gspec[64], what[96];
        const char *fm = forms[i].freemap == FILSYS_FREEMAP_BITMAP ? "bitmap" : "bigmap";
        snprintf(gspec, sizeof gspec, "blocksize=%u,freemap=%s", forms[i].blocksize, fm);
        snprintf(img, sizeof img, "test_matrix_%s_%s.img", forms[i].name, fm);
        unlink(img);
        filsys_geom_t geom = { forms[i].blocksize, forms[i].freemap, NULL };
        if (mkfs_image(forms[i].edition, img, 1000, &geom) != 0) {
            snprintf(what, sizeof what, "%s %s mkfs", forms[i].name, fm);
            ok(what, 0);
            unlink(img);
            continue;
        }
        filsys_t *fs;
        if (filsys_open_arch(&fs, forms[i].edition, img, 0, 0, 0, 0, NULL,
                             NULL, 0, &geom, 0, NULL)) {
            snprintf(what, sizeof what, "%s %s open", forms[i].name, fm);
            ok(what, 0);
            unlink(img);
            continue;
        }

        uint64_t sz = 8192;   /* several blocks, past the direct-block boundary */
        uint8_t *buf = malloc(sz), *back = malloc(sz);
        int wr = 0, rd = 0, trunc_ok = 0;
        if (buf && back) {
            for (uint64_t j = 0; j < sz; j++)
                buf[j] = (uint8_t)(j & 0x7f);
            filsys_create(fs, "/big", 0644, 0, 0, NULL);
            wr = filsys_write(fs, "/big", buf, (size_t)sz, 0) == (int)sz;
            memset(back, 0, sz);
            rd = wr && filsys_read(fs, "/big", back, (size_t)sz, 0) == (int)sz &&
                 memcmp(buf, back, sz) == 0;
            trunc_ok = filsys_truncate(fs, "/big", 0) == 0;
            filsys_unlink(fs, "/big", 0);
        }
        free(buf);
        free(back);
        snprintf(what, sizeof what, "%s %s write", forms[i].name, fm); ok(what, wr);
        snprintf(what, sizeof what, "%s %s read", forms[i].name, fm);  ok(what, rd);
        snprintf(what, sizeof what, "%s %s truncate", forms[i].name, fm); ok(what, trunc_ok);
        filsys_close(fs);

        char fcmd[512];
        const char *out = "";
        snprintf(fcmd, sizeof fcmd, "./fsck.filsys -f -v %s -g %s %s",
                 forms[i].name, gspec, img);
        out = tool_says(fcmd);
        snprintf(what, sizeof what, "%s %s fsck clean", forms[i].name, fm);
        ok(what, strstr(out, "errors=0") && strstr(out, "missing=0") &&
                 strstr(out, "dup=0"));
        unlink(img);
    }
}

/* The statfs-vs-fsck invariant: for every mkfs-able edition, the free-block and
 * free-inode counts statfs reports must equal what fsck -f computes by walking
 * the free list and i-list.  This catches a format whose on-disk totals are
 * unreadable or unmaintained (e.g. 32V/System III's pack4 superblock), where
 * statfs would silently report zero or a stale count. */
static void statfs_fsck_agreement(void) {
    for (size_t i = 0; ; i++) {
        struct fmt f;
        int frc = fmt_at(i, &f);
        if (!frc)
            break;
        if (frc < 0)
            continue;

        char img[64], what[128];
        snprintf(img, sizeof img, "test_matrix_%s_statfs.img", f.name);
        unlink(img);
        if (mkfs_image(f.edition, img, f.blocks, NULL) != 0) {
            snprintf(what, sizeof what, "%s statfs mkfs", f.name);
            ok(what, 0);
            unlink(img);
            continue;
        }

        filsys_t *fs = NULL;
        int rc = filsys_open(&fs, f.edition, img, 1, 0, getuid(), getgid(), NULL);
        if (rc) {
            snprintf(what, sizeof what, "%s statfs open", f.name);
            ok(what, 0);
            unlink(img);
            continue;
        }
        filsys_statfs_t st;
        rc = filsys_statfs(fs, &st);
        filsys_close(fs);
        if (rc) {
            snprintf(what, sizeof what, "%s statfs call", f.name);
            ok(what, 0);
            unlink(img);
            continue;
        }

        uint64_t fb = 0, fi = 0;
        if (fsck_free_counts(f.name, img, &fb, &fi) != 0) {
            snprintf(what, sizeof what, "%s fsck summary parse", f.name);
            ok(what, 0);
            unlink(img);
            continue;
        }
        snprintf(what, sizeof what, "%s statfs free blocks == fsck", f.name);
        ok(what, (uint64_t)st.bfree == fb);
        /* V1 and PDP-7 reserve inode numbers outside their allocatable range (V1's
         * inode map starts at inode 41; PDP-7 reserves the low inodes), so fsck's
         * all-inodes walk counts those reserved slots as free while statfs reports
         * only the allocatable ones.  The free-block invariant is the universal
         * one; the free-inode invariant applies to the editions whose inode space
         * is a single contiguous allocatable range. */
        if (f.edition != FILSYS_V1 && f.edition != FILSYS_PDP7 &&
            f.edition != FILSYS_UFS1 && f.edition != FILSYS_UFS2) {   /* which keep inodes 0 and 1 */
            snprintf(what, sizeof what, "%s statfs free inodes == fsck", f.name);
            ok(what, (uint64_t)st.ffree == fi);
        } else {
            skip_for(f.name, "statfs free inodes == fsck",
                     "some inode numbers are reserved and cannot be allocated");
        }
        unlink(img);
    }
}

/* The ownership table + mutation trace (instrument.c) are compiled only with
 * FILSYS_INSTRUMENT; without it every hook is a no-op and there is nothing to
 * assert.  With it, a run of the allocator/directory transitions must leave
 * zero violations: no block handed out twice, none freed while already free.
 * This is the "allocator test on its own" that the crash/fault prefixes only
 * reach indirectly through fsck. */
static void instrument_test(void) {
#ifdef FILSYS_INSTRUMENT
    for (size_t i = 0; ; i++) {
        struct fmt f;
        int frc = fmt_at(i, &f);
        if (!frc)
            break;
        if (frc < 0 || f.nowrite)
            continue;

        char img[64], what[128];
        snprintf(img, sizeof img, "test_matrix_%s_instr.img", f.name);
        unlink(img);
        /* The table is a global: disable it across mkfs, whose salvage op
         * (makefree) bulk-bfrees every free block to rebuild the free list --
         * those are not the mutations under test. */
        filsys_instr_reset(0);
        if (mkfs_image(f.edition, img, f.blocks, NULL) != 0) { ok("instr mkfs", 0); unlink(img); continue; }
        filsys_t *fs;
        if (filsys_open(&fs, f.edition, img, 0, 0, 0, 0, NULL)) {
            ok("instr open", 0); unlink(img); continue;
        }

        filsys_instr_reset(f.nblk);

        /* Exercise allocator + directory transitions end to end. */
        uint8_t buf[8192];
        memset(buf, 'x', sizeof buf);
        filsys_create(fs, "/f", 0644, 0, 0, NULL);
        filsys_write(fs, "/f", buf, sizeof buf, 0);   /* multi-block: several balloc */
        filsys_link(fs, "/f", "/g");
        filsys_mkdir(fs, "/d", 0755, 0, 0);
        filsys_rename(fs, "/g", "/d/h", 0, 0);
        filsys_truncate(fs, "/f", 0);                 /* bfree the blocks back */
        filsys_unlink(fs, "/d/h", 0);
        filsys_rmdir(fs, "/d");
        filsys_unlink(fs, "/f", 0);

        int v = filsys_instr_violations();
        snprintf(what, sizeof what, "%s instrumentation (violations=%d)", f.name, v);
        ok(what, v == 0);

        filsys_close(fs);
        unlink(img);
        /* Leave the table disabled so a later test's mkfs (makefree -> bfree)
         * does not fire on a stale ownership table. */
        filsys_instr_reset(0);
    }
#else
    skip("instrumentation", "built without FILSYS_INSTRUMENT");
#endif
}

/* Does directory `path` contain an entry named `name`?  The iterator hands back
 * every entry, "." and ".." included where they are real on-disk names. */
static int dir_has(filsys_t *fs, const char *path, const char *name) {
    uint32_t ino;
    if (filsys_lookup(fs, path, &ino, NULL) != 0)
        return 0;
    filsys_iter_t it;
    if (filsys_dir_seek(fs, ino, 0, &it) != 0)
        return 0;
    size_t want = strlen(name);
    uint32_t eino; const char *n; uint16_t namlen; uint64_t next;
    int found = 0;
    while (filsys_dir_next(&it, &eino, &n, &namlen, &next) == 1) {
        if (namlen == want && memcmp(n, name, want) == 0) {
            found = 1;
            break;
        }
    }
    filsys_dir_release(&it);
    return found;
}

/* 2.11BSD directory records must not span a 512-byte DIRBLKSIZ boundary: a new
 * entry that would cross one pads the previous record to the chunk edge and
 * starts the entry at the next boundary.  Grow a directory past several chunk
 * boundaries with maximum-length names and require every name to round-trip
 * plus fsck to stay clean -- a spanning record stops the iterator, so the names
 * behind it would be lost and the link counts would read as missing. */
/* 2.11BSD directories hold whole 512-byte chunks: entries go into the slack
 * of existing records, the directory grows a chunk at a time, and a removed
 * entry joins the record before it.  The image stays autodetected. */
static void bsd211_dir_chunk_test(void) {
    const char *img = "test_matrix_bsddir.img";
    char cmd[256], nm[32];
    unlink(img);
    snprintf(cmd, sizeof cmd, "./mkfs.filsys -v bsd211 %s 2000", img);
    int status;
    tool_run(cmd, &status);
    if (status != 0)
        ok("bsd211: mkfs for the directory test", 0);
    filsys_t *fs = NULL;
    const char *err = NULL;
    int made = 0, aligned = 1;
    filsys_stat_t st;
    uint64_t full = 0;
    if (filsys_open_arch(&fs, FILSYS_BSD211, img, 0, 0, 0, 0, NULL, NULL, 0, NULL,
                         1, &err) == 0) {
        uint32_t ino;
        for (int i = 0; i < 80; i++) {
            snprintf(nm, sizeof nm, "/file-with-a-long-name-%02d", i);
            made += filsys_create(fs, nm, 0644, 0, 0, &ino) == 0;
            if (filsys_stat_ino(fs, 2, &st) || st.size % 512)
                aligned = 0;
        }
        full = st.size;
        for (int i = 0; i < 80; i += 2) {
            snprintf(nm, sizeof nm, "/file-with-a-long-name-%02d", i);
            made += filsys_unlink(fs, nm, 0) == 0;
        }
        for (int i = 0; i < 20; i++) {
            snprintf(nm, sizeof nm, "/again-%02d", i);
            made += filsys_create(fs, nm, 0644, 0, 0, &ino) == 0;
        }
        filsys_stat_ino(fs, 2, &st);
        filsys_close(fs);
    }
    ok("bsd211: 80 creates, 40 removes, 20 creates", made == 140);
    ok("bsd211: the root grows by whole 512-byte chunks", aligned && st.size % 512 == 0);
    ok("bsd211: new entries fill the freed slack (the root does not grow)",
       full > 512 && st.size == full);
    snprintf(cmd, sizeof cmd, "./fsck.filsys -n %s 2>&1", img);
    const char *out = tool_says(cmd);
    ok("bsd211: autodetected and clean after it all",
       strstr(out, "errors=0") && !strstr(out, "cannot determine"));
    unlink(img);
}

static void bsd211_dir_framing(void) {
    char img[64] = "test_matrix_bsd211_framing.img";
    unlink(img);
    if (mkfs_image(FILSYS_BSD211, img, 4000, NULL) != 0) { ok("bsd211 framing mkfs", 0); return; }
    filsys_t *fs;
    if (filsys_open(&fs, FILSYS_BSD211, img, 0, 0, 0, 0, NULL)) { ok("bsd211 framing open", 0); unlink(img); return; }

    filsys_mkdir(fs, "/d", 0755, 0, 0);

    /* 16 maximum-length names: each record is dirsiz(63)=72 bytes, so the 8th
     * and later entries in a fresh 20-byte directory cross a 512-byte boundary. */
    enum { N = 16 };
    char name[BSD211_MAXNAMLEN + 1], path[80];
    memset(name, 'x', BSD211_MAXNAMLEN);
    name[BSD211_MAXNAMLEN] = 0;
    for (int k = 0; k < N; k++) {
        name[BSD211_MAXNAMLEN - 1] = "0123456789abcdef"[k];
        snprintf(path, sizeof path, "/d/%s", name);
        filsys_create(fs, path, 0644, 0, 0, NULL);
    }

    int all = 1;
    for (int k = 0; k < N && all; k++) {
        name[BSD211_MAXNAMLEN - 1] = "0123456789abcdef"[k];
        if (!dir_has(fs, "/d", name))
            all = 0;
    }
    ok("bsd211 dir framing: names survive chunk boundaries", all);

    filsys_close(fs);
    ok("bsd211 dir framing: fsck clean", fsck_is_clean("bsd211", img));
    unlink(img);
}

/* A directory that spans many blocks and is mutated (unlink/rename) between
 * reads must keep a consistent listing: surviving names present, removed names
 * gone, and the longest legal name intact.  This is the area most exposed to
 * the macFUSE non-zero-first-offset readdir behaviour. */
static void readdir_randomized(void) {
    enum { N = 2000 };
    for (size_t i = 0; ; i++) {
        struct fmt f;
        int frc = fmt_at(i, &f);
        if (!frc)
            break;
        if (frc < 0 || f.nowrite)
            continue;

        char img[64], what[128], nm[80];
        snprintf(img, sizeof img, "test_matrix_%s_readdir.img", f.name);
        unlink(img);
        if (mkfs_image(f.edition, img, f.blocks, NULL) != 0) { ok("readdir mkfs", 0); unlink(img); continue; }
        filsys_t *fs;
        if (filsys_open(&fs, f.edition, img, 0, 0, 0, 0, NULL)) { ok("readdir open", 0); unlink(img); continue; }

        filsys_mkdir(fs, "/d", 0755, 0, 0);
        for (int k = 0; k < N; k++) {
            snprintf(nm, sizeof nm, "/d/f%d", k);
            filsys_create(fs, nm, 0644, 0, 0, NULL);
        }

        /* mutate: delete every 3rd, rename every 5th survivor */
        for (int k = 0; k < N; k++) {
            if (k % 3 == 0) {
                snprintf(nm, sizeof nm, "/d/f%d", k);
                filsys_unlink(fs, nm, 0);
            } else if (k % 5 == 0) {
                char from[80], to[80];
                snprintf(from, sizeof from, "/d/f%d", k);
                snprintf(to, sizeof to, "/d/r%d", k);
                filsys_rename(fs, from, to, 0, 0);
            }
        }

        snprintf(what, sizeof what, "%s readdir unlink/rename listing", f.name);
        ok(what,
           dir_has(fs, "/d", "f1") && !dir_has(fs, "/d", "f0") &&
           dir_has(fs, "/d", "r5") && !dir_has(fs, "/d", "f5") &&
           dir_has(fs, "/d", "f2") && !dir_has(fs, "/d", "f3"));

        /* the longest legal name round-trips */
        uint32_t maxnl = filsys_getformat(f.edition).max_namlen;
        char lname[256], lpath[264];
        for (uint32_t c = 0; c < maxnl; c++)
            lname[c] = (char)('a' + (c % 26));
        lname[maxnl] = 0;
        snprintf(lpath, sizeof lpath, "/d/%s", lname);
        snprintf(what, sizeof what, "%s readdir long name", f.name);
        ok(what, filsys_create(fs, lpath, 0644, 0, 0, NULL) == 0 && dir_has(fs, "/d", lname));

        filsys_close(fs);
        unlink(img);
    }
}

/* The range primitive: a block number past the end of the image must be
 * rejected at the block-I/O boundary -- with -EINVAL -- rather than read or
 * written out of bounds.  A synthetic descriptor with imgsize == 4096 stands in
 * for a 4 KB image, so the check is exercised without real I/O. */
/* A directory has no holes: a block past its last written one, inside its
 * size, does not exist, and reading it is an error (filsys_dir_read), never a
 * block of zeros.  fsck reports it instead of walking the directory to its
 * claimed size (a forged size made the checker read gigabytes of nothing). */
static void dir_hole_test(void) {
    const char *img = "test_matrix_dirhole.img";
    unlink(img);
    if (mkfs_image(FILSYS_V7, img, 2000, NULL) != 0) { ok("dir hole: mkfs", 0); return; }
    filsys_t *fs = NULL;
    uint32_t ino = 0;
    filsys_inode_t ip;
    int ready = filsys_open(&fs, FILSYS_V7, img, 0, 0, 0, 0, NULL) == 0 &&
                filsys_mkdir(fs, "/d", 0755, 0, 0) == 0 &&
                filsys_lookup(fs, "/d", &ino, &ip) == 0;
    if (fs)
        filsys_close(fs);
    if (ready) {
        /* Grow the directory's size, not its blocks: open the edition as
         * fsck does, since filsys_t is opaque here. */
        filsys_edition_t e = {0};
        e.desc = filsys_getformat(FILSYS_V7);
        v7_inode_t raw;
        ready = filsys_fl_alloc(&e, &e.desc) == 0 &&
                v7fs_open(&e, img, 0, &e.desc, 0) == 0;
        if (ready) {
            ready = v7fs_read_inode(&e, ino, &raw) == 0;
            raw.size = 64u * e.desc.bsize;   /* 63 blocks that do not exist */
            ready = ready && v7fs_write_inode(&e, ino, &raw) == 0;
            v7fs_close(&e);
        }
        filsys_fl_free(&e);
    }
    ok("dir hole: image prepared", ready);
    char cmd[256];
    snprintf(cmd, sizeof cmd, "./fsck.filsys -n -v v7 %s", img);
    const char *out = tool_says(cmd);
    ok("dir hole: fsck reports the unreadable directory",
       strstr(out, "unreadable past byte") != NULL);
    unlink(img);
}

static void range_check_test(void) {
    filsys_edition_t fs = {0};
    fs.desc = filsys_getformat(FILSYS_V7);
    uint8_t buf[512];

    fs.imgsize = 4096;
    ok("range: accept in-range block", filsys_check_range(&fs, 0, 512) == 0);
    ok("range: reject past-end range", filsys_check_range(&fs, 4000, 200) == -EINVAL);
    ok("range: reject out-of-range block read",
       v7fs_read_block(&fs, 0xFFFFFFu, buf) == -EINVAL);

    fs.imgsize = 0;   /* unknown size (mkfs/detect): unchecked */
    ok("range: unknown size is unchecked", filsys_check_range(&fs, UINT64_MAX, 512) == 0);
}

/* On-disk numbers that size an array or an allocation are checked: the count
 * in a free-list chain block, and a 2.11BSD directory's size. */
static void damaged_count_tests(void) {
    const char *img = "test_matrix_count.img";
    filsys_edition_t fs = {0};
    fs.desc = filsys_getformat(FILSYS_V7);
    fs.fd = open(img, O_RDWR | O_CREAT | O_TRUNC, 0666);
    fs.io = &filsys_io_file;
    fs.isize = 10;
    fs.fsize = 100;
    filsys_bno_t *cache = calloc(fs.desc.nicfree, sizeof *cache);
    uint8_t blk[512];
    memset(blk, 0xff, sizeof blk);
    if (fs.fd < 0 || !cache || pwrite(fs.fd, blk, sizeof blk, 50 * 512) != 512) {
        ok("damaged chain block: setup", 0);
    } else {
        fs.fl.free = cache;
        fs.fl.free[0] = 50;
        fs.fl.nfree = 1;
        filsys_bno_t bno = 0;
        ok("damaged chain block: allocation is -EIO and the list is left as it was",
           v7fs_balloc(&fs, &bno) == -EIO && fs.fl.nfree == 1 && fs.fl.free[0] == 50);
    }
    if (fs.fd >= 0)
        close(fs.fd);
    free(cache);
    unlink(img);

    filsys_edition_t bsd = {0};
    bsd.desc = filsys_getformat(FILSYS_BSD211);
    bsd.fsize = 100;
    v7_inode_t ip = {0};
    ip.size = 0x7fffffff;
    uint32_t ino;
    ok("bsd211: a directory larger than its filesystem is -EIO",
       bsd211_dir_lookup(&bsd, &ip, "x", &ino) == -EIO);
}

/* disklabel.filsys refuses what it cannot write, and leaves the disk as it
 * found it: no new file, no longer image. */
static void disklabel_refusal_tests(void) {
    const char *img = "test_matrix_refuse.img";
    static const char *const args[] = {
        "-t nosuch -g 100/4/17",
        "-t mbr -g 100/4/17 -s 1:999999:10",
        "-t mbr -g 100/4/17 -s 1:-1",
        "-t mbr -g 100/4/17 -s 1:63:18446744073709551615c",
        "-t mbr -g -1/4/17 -s 1:63",
        "-t mbr -g 4294967295/65536/65536 -s 1:63",
        "-t mbr -g 100/4/17 -s 1:63:1000:256",
        "-t mbr -g 100/4/17 -s 1:63:1000:5",
        "-t bsd211 -g 70000/4/17 -s 0:0:1000",
        "-t bsd211 -g 100/300/300 -s 0:0:1000",
    };
    char cmd[256], out[1024], what[160];
    struct stat st;
    for (size_t k = 0; k < sizeof args / sizeof args[0]; k++) {
        unlink(img);
        snprintf(cmd, sizeof cmd, "./disklabel.filsys %s %s 2>&1; echo rc=$?", args[k], img);
        tool_out(cmd, out, sizeof out);
        snprintf(what, sizeof what, "disklabel %s: refused, no file left", args[k]);
        ok(what, strstr(out, "rc=1") && stat(img, &st) != 0);
    }
    int fd = open(img, O_RDWR | O_CREAT | O_TRUNC, 0666);
    int made = fd >= 0 && ftruncate(fd, 4096) == 0;
    if (fd >= 0)
        close(fd);
    snprintf(cmd, sizeof cmd, "./disklabel.filsys -t unixpc -g 100/4/17 -s 1:3 %s 2>&1; echo rc=$?",
             img);
    tool_out(cmd, out, sizeof out);
    ok("disklabel -t unixpc refused: the image keeps its length",
       made && strstr(out, "rc=1") && stat(img, &st) == 0 && st.st_size == 4096);
    unlink(img);
}

/* mkfs.filsys takes a number whole or not at all. */
static void mkfs_number_tests(void) {
    const char *img = "test_matrix_num.img";
    static const char *const args[] = {
        "%s 5000000000", "%s 10k", "-- %s -1", "-m 65536 %s 2000", "-n x %s 2000",
        "-o 18446744073709551615 %s 2000", "-B 4294967808 %s 2000",
    };
    char tail[128], cmd[256], out[1024], what[160];
    struct stat st;
    for (size_t k = 0; k < sizeof args / sizeof args[0]; k++) {
        unlink(img);
        snprintf(tail, sizeof tail, args[k], img);
        snprintf(cmd, sizeof cmd, "./mkfs.filsys -v v7 %s 2>&1; echo rc=$?", tail);
        tool_out(cmd, out, sizeof out);
        snprintf(what, sizeof what, "mkfs %s: refused, no file made", tail);
        ok(what, strstr(out, "rc=1") && strstr(out, "bad ") && stat(img, &st) != 0);
    }
    unlink(img);
}

/* The four boot flags of an image's MBR, as a bit mask of the set entries. */
static int active_mask(const char *img) {
    uint8_t s[512];
    int fd = open(img, O_RDONLY), mask = -1;
    if (fd >= 0 && pread(fd, s, 512, 0) == 512) {
        mask = 0;
        for (int i = 0; i < 4; i++)
            if (s[446 + 16 * i] == 0x80)
                mask |= 1 << i;
    }
    if (fd >= 0)
        close(fd);
    return mask;
}

/* tool_out of a command made from a format. */
__attribute__((format(printf, 3, 4)))
static void run_fmt(char *out, size_t n, const char *fmt, ...) {
    char cmd[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(cmd, sizeof cmd, fmt, ap);
    va_end(ap);
    tool_out(cmd, out, n);
}

/* How many bytes of two files of one length differ; -1 when they cannot be
 * compared.  In C: cmp(1) is not everywhere, and wc(1) pads on some. */
static long bytes_differing(const char *a, const char *b) {
    FILE *f = fopen(a, "rb"), *g = fopen(b, "rb");
    long n = -1;
    if (f && g) {
        int x, y;
        n = 0;
        do {
            x = getc(f);
            y = getc(g);
            n += x != y;
        } while (x != EOF && y != EOF);
        if (x != y)
            n = -1;
    }
    if (f)
        fclose(f);
    if (g)
        fclose(g);
    return n;
}

/* disklabel.filsys -a: the MBR's active partition. */
static void active_partition_tests(void) {
    const char *img = "test_matrix_active.img", *copy = "test_matrix_active.cpy";
    char out[2048];
    const char *table = "-g 100/4/17 -s 1:63:1000 -s 2:1063:1000";
    unlink(img);
    run_fmt(out, sizeof out, "./disklabel.filsys -t mbr -a 2 %s %s 2>&1; echo rc=$?", table, img);
    ok("-a 2 with -t mbr", strstr(out, "rc=0") && active_mask(img) == 2 &&
       strstr(out, "active: MBR entry 2") && strstr(out, "-t mbr -a 2 "));
    run_fmt(out, sizeof out, "./disklabel.filsys -t mbr %s %s 2>&1; echo rc=$?", table, img);
    ok("a relabel without -a keeps the active entry",
       strstr(out, "rc=0") && active_mask(img) == 2);
    run_fmt(out, sizeof out, "cp %s %s; ./disklabel.filsys -a 1 %s >/dev/null 2>&1; echo rc=$?",
        img, copy, img);
    ok("-a 1 alone changes the two flag bytes and nothing else",
       strstr(out, "rc=0") && bytes_differing(copy, img) == 2 && active_mask(img) == 1);
    run_fmt(out, sizeof out, "./disklabel.filsys -a none %s 2>&1; echo rc=$?", img);
    ok("-a none", strstr(out, "rc=0") && active_mask(img) == 0 && strstr(out, "active: none") &&
       strstr(out, "-t mbr -a none "));
    run_fmt(out, sizeof out, "./disklabel.filsys -a 3 %s 2>&1; echo rc=$?", img);
    ok("-a of an empty entry is refused", strstr(out, "rc=1") && active_mask(img) == 0);
    run_fmt(out, sizeof out, "./disklabel.filsys -a 5 %s 2>&1; echo rc=$?", img);
    ok("-a 5 is refused", strstr(out, "rc=1") != NULL);
    unlink(img);
    run_fmt(out, sizeof out, "./disklabel.filsys -t mbr -a 3 %s %s 2>&1; echo rc=$?", table, img);
    ok("-t with -a of no slice is refused, no file left",
       strstr(out, "rc=1") && access(img, F_OK) != 0);
    run_fmt(out, sizeof out, "./disklabel.filsys -t smi -a 1 -g 100/4/17 %s 2>&1; echo rc=$?", img);
    ok("-a on a label with no MBR is refused", strstr(out, "no active partition") &&
       strstr(out, "rc=1") && access(img, F_OK) != 0);
    static const char *const nested[] = { "vtoc", "solaris", "freebsd", "openbsd", "netbsd",
                                          "dragonfly" };
    for (size_t k = 0; k < sizeof nested / sizeof nested[0]; k++) {
        char what[96];
        unlink(img);
        run_fmt(out, sizeof out, "./disklabel.filsys -t %s -g 100/4/17 %s 2>&1; echo rc=$?", nested[k], img);
        int made = strstr(out, "rc=0") && active_mask(img) == 1;
        run_fmt(out, sizeof out, "./disklabel.filsys -t %s -a none -g 100/4/17 %s 2>&1; echo rc=$?", nested[k], img);
        int off = strstr(out, "rc=0") && active_mask(img) == 0 && strstr(out, "-a none ");
        run_fmt(out, sizeof out, "./disklabel.filsys -a 1 %s 2>&1; echo rc=$?", img);
        snprintf(what, sizeof what, "%s: active by default, -a none, -a 1", nested[k]);
        ok(what, made && off && strstr(out, "rc=0") && active_mask(img) == 1 &&
           strstr(out, "active: MBR entry 1"));
    }
    unlink(img);
    unlink(copy);
}

/* Overwrite every run of bytes `from` in the image with `to`, of one length. */
static int patch_bytes(const char *img, const char *from, const char *to, size_t n) {
    int fd = open(img, O_RDWR), hits = 0;
    off_t end = fd < 0 ? 0 : lseek(fd, 0, SEEK_END);
    uint8_t *d = end > 0 ? malloc((size_t)end) : NULL;
    if (d && pread(fd, d, (size_t)end, 0) == (ssize_t)end)
        for (off_t i = 0; i + (off_t)n <= end; i++)
            if (!memcmp(d + i, from, n))
                hits += pwrite(fd, to, n, i) == (ssize_t)n;
    free(d);
    if (fd >= 0)
        close(fd);
    return hits;
}

/* extract.filsys: the tree comes out as it is on the disk, and an image built
 * to write outside the destination does not. */
static void extract_tests(void) {
    const char *img = "test_matrix_extract.img", *dir = "test_matrix_extract.out";
    char out[2048], p[128];
    struct stat a, b;
    run_fmt(out, sizeof out, "rm -rf %s test_matrix_outside", dir);
    filsys_t *fs = NULL;
    uint8_t data[3000];
    for (size_t i = 0; i < sizeof data; i++)
        data[i] = (uint8_t)(i % 251);
    if (mkfs_image(FILSYS_BSD211, img, 4000, NULL) != 0 ||
        filsys_open(&fs, FILSYS_BSD211, img, 0, 0, 0, 0, NULL)) {
        ok("extract: image", 0);
        return;
    }
    filsys_mkdir(fs, "/d", 0755, 0, 0);
    filsys_create(fs, "/d/f", 0640, 0, 0, NULL);
    filsys_write(fs, "/d/f", data, sizeof data, 0);
    filsys_link(fs, "/d/f", "/d/g");
    filsys_create(fs, "/sparse", 0, 0, 0, NULL);
    filsys_write(fs, "/sparse", "end", 3, 100000);
    filsys_symlink(fs, "d/f", "/s");
    /* what the hostile names are made of */
    filsys_create(fs, "/qqqqqqqq", 0644, 0, 0, NULL);
    ok("extract: the trap link", filsys_symlink(fs, "../test_matrix_outside", "/trapAAAA") == 0);
    filsys_mkdir(fs, "/trapBBBB", 0755, 0, 0);
    filsys_create(fs, "/trapBBBB/planted", 0644, 0, 0, NULL);
    filsys_create(fs, "/cleared", 0644, 0, 0, NULL);
    uint32_t cleared = 0, child;
    filsys_iter_t it;
    const char *name;
    uint16_t len;
    uint64_t next;
    if (!filsys_dir_seek(fs, filsys_rootino(fs), 0, &it)) {
        while (filsys_dir_next(&it, &child, &name, &len, &next) == 1)
            if (len == 7 && !memcmp(name, "cleared", 7))
                cleared = child;
        filsys_dir_release(&it);
    }
    filsys_close(fs);

    run_fmt(out, sizeof out, "./extract.filsys %s %s 2>&1; echo rc=$?", img, dir);
    ok("extract: a clean image", strstr(out, "rc=0") != NULL);
    uint8_t back[3000];
    snprintf(p, sizeof p, "%s/d/f", dir);
    int fd = open(p, O_RDONLY);
    ok("extract: a file's bytes", fd >= 0 && read(fd, back, sizeof back) == sizeof back &&
       !memcmp(back, data, sizeof data));
    if (fd >= 0)
        close(fd);
    int have = stat(p, &a) == 0;
    snprintf(p, sizeof p, "%s/d/g", dir);
    ok("extract: a hard link is one file, its mode kept",
       have && stat(p, &b) == 0 && a.st_ino == b.st_ino && (a.st_mode & 0777) == 0640);
    snprintf(p, sizeof p, "%s/sparse", dir);
    ok("extract: a sparse file of mode 0 can be read, at its size",
       stat(p, &a) == 0 && a.st_size == 100003 && (a.st_mode & 0600) == 0600);
    snprintf(p, sizeof p, "%s/s", dir);
    char target[64] = "";
    ok("extract: a symbolic link", readlink(p, target, sizeof target - 1) == 3 &&
       !strcmp(target, "d/f"));
    run_fmt(out, sizeof out, "./extract.filsys %s %s 2>&1; echo rc=$?", img, dir);
    ok("extract: a destination with files in it is refused",
       strstr(out, "not empty") && strstr(out, "rc=2"));

    /* A name whose inode has been cleared, as on an AT&T 3B2 floppy:
     * 64-byte inodes from the third 1K block. */
    static const uint8_t zeros[64];
    fd = open(img, O_WRONLY);
    int zapped = fd >= 0 && cleared &&
                 pwrite(fd, zeros, 64, 2048 + (off_t)(cleared - 1) * 64) == 64;
    if (fd >= 0)
        close(fd);
    run_fmt(out, sizeof out, "rm -rf %s; ./extract.filsys %s %s 2>&1; echo rc=$?", dir, img, dir);
    snprintf(p, sizeof p, "%s/cleared", dir);
    ok("extract: a name with a free inode is reported, not made",
       zapped && strstr(out, "cleared: names a free inode") && strstr(out, "rc=1") &&
       access(p, F_OK) != 0);

    /* A name that climbs out, and a directory named like a symbolic link that
     * points out. */
    int made = patch_bytes(img, "qqqqqqqq", "../../zz", 8) > 0 &&
               patch_bytes(img, "trapBBBB", "trapAAAA", 8) > 0;
    run_fmt(out, sizeof out, "rm -rf %s; mkdir test_matrix_outside; "
            "./extract.filsys %s %s 2>&1; echo rc=$?; ls -A test_matrix_outside", dir, img, dir);
    ok("extract: a name with '/' and a name used twice are refused, nothing outside",
       made && strstr(out, "no file can have") && strstr(out, "trapAAAA: File exists") &&
       strstr(out, "rc=1") &&
       !strstr(out, "planted") && access("../zz", F_OK) != 0);
    run_fmt(out, sizeof out, "rm -rf %s test_matrix_outside", dir);
    unlink(img);
}

/* A repair prompt with end-of-input stdin (a non-tty, e.g. /dev/null or a
 * closed pipe) must decline rather than spin forever re-reading EOF.  Run the
 * query in a child bounded by an alarm: if it regresses into a spin the child
 * dies of SIGALRM and the wait reports it as a failure instead of hanging the
 * whole suite. */
static void query_eof_declines(void) {
    pid_t pid = fork();
    if (pid == 0) {
        if (freopen("/dev/null", "r", stdin) == NULL)
            _exit(2);
        if (freopen("/dev/null", "w", stdout) == NULL)
            _exit(2);
        alarm(2);
        _exit(filsys_query(FILSYS_CK_ASK, "test repair") ? 1 : 0);
    }
    int st = 0;
    if (pid > 0)
        waitpid(pid, &st, 0);
    ok("interactive query declines on EOF (no spin)",
       pid > 0 && WIFEXITED(st) && WEXITSTATUS(st) == 0);
}

/* The extent-mapping primitive (filsys_bmap_ino): a written block maps to a
 * physical run, an unwritten block is a hole, and the extent clamps at the
 * first transition. */
static void bmap_extent(void) {
    char img[64] = "test_matrix_bmap.img";
    unlink(img);
    if (mkfs_image(FILSYS_V7, img, 2000, NULL) != 0) { ok("bmap: mkfs", 0); return; }
    filsys_t *fs;
    if (filsys_open(&fs, FILSYS_V7, img, 0, 0, 0, 0, NULL)) { ok("bmap: open", 0); unlink(img); return; }

    uint32_t ino;
    if (filsys_create(fs, "/f", 0644, 0, 0, &ino) != 0) {
        ok("bmap: create", 0);
        filsys_close(fs);
        unlink(img);
        return;
    }

    uint8_t buf[512];
    memset(buf, 0xab, sizeof buf);
    filsys_write(fs, "/f", buf, 512, 0);      /* block 0 */
    filsys_write(fs, "/f", buf, 512, 1024);   /* block 2; block 1 stays a hole */

    uint64_t paddr, plen;
    int type;
    int r0 = filsys_bmap_ino(fs, ino, 0, 512, &paddr, &plen, &type);
    ok("bmap: written block is mapped",
       r0 == 0 && type == FILSYS_BMAP_MAPPED && paddr != 0 && plen == 512);
    int r1 = filsys_bmap_ino(fs, ino, 512, 512, &paddr, &plen, &type);
    ok("bmap: unwritten block is a hole",
       r1 == 0 && type == FILSYS_BMAP_HOLE && paddr == 0 && plen == 512);
    int r2 = filsys_bmap_ino(fs, ino, 0, 1024, &paddr, &plen, &type);
    ok("bmap: extent clamps at the hole",
       r2 == 0 && type == FILSYS_BMAP_MAPPED && plen == 512);

    filsys_close(fs);
    unlink(img);
}

/* Sector 0 of the 186 MB image, bytes past this prefix are zero. */
static const uint8_t vhb_186_prefix[] = {
    0x55, 0x51, 0x56, 0x51, 0x05, 0xe9, 0x4d, 0xca, 0x57, 0x49, 0x4e, 0x43, 0x48, 0x45, 0x05, 0x78,
    0x00, 0x10, 0x00, 0x11, 0x01, 0x10, 0x08, 0x00, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x10, 0x00, 0x00, 0x02, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0x00, 0x17,
    0x00, 0x00, 0x00, 0x01, 0x00, 0x01
};

static int contains(const uint8_t *p, size_t n, const char *s) {
    size_t m = strlen(s);
    if (m > n)
        return 0;
    for (size_t i = 0; i + m <= n; i++)
        if (memcmp(p + i, s, m) == 0)
            return 1;
    return 0;
}

static void vhb_finish(uint8_t sec[1024]) {
    bo_put32be(sec + 4, 0);
    uint32_t sum = 0;
    for (int i = 0; i < 256; i++)
        sum += bo_get32be(sec + 4 * i);
    bo_put32be(sec + 4, 0xffffffffu - sum);
}

/* Hand-built label.  starts[i] == 0 means "absent" for i != 0.  newstyle=0
 * stores a 16-bit start and a 16-bit block count in each partition word. */
static void vhb_build(uint8_t sec[1024], uint16_t cyls, uint16_t heads, uint16_t psectrk,
                      int newstyle, const uint32_t *start, const uint16_t *count) {
    memset(sec, 0, 1024);
    bo_put32be(sec, UNIXPC_MAGIC);
    memcpy(sec + 8, "WINCHE", 6);
    bo_put16be(sec + 14, cyls);
    bo_put16be(sec + 16, heads);
    bo_put16be(sec + 18, psectrk);
    bo_put16be(sec + 20, (uint16_t)(heads * psectrk));
    sec[22] = newstyle ? 0x08 : 0;
    bo_put16be(sec + 24, 512);
    for (int i = 0; i < 16; i++) {
        if (newstyle)
            bo_put32be(sec + 26 + 4 * i, start ? start[i] : 0);
        else {
            bo_put16be(sec + 26 + 4 * i, start ? (uint16_t)start[i] : 0);
            bo_put16be(sec + 28 + 4 * i, count ? count[i] : 0);
        }
    }
    bo_put32be(sec + 90, 2);  /* loader block */
    bo_put16be(sec + 94, 1);
    bo_put32be(sec + 96, 1);  /* bad-block table block */
    bo_put16be(sec + 100, 1);
    vhb_finish(sec);
}

static void bbt_checksum(uint8_t blk[1024]) {
    bo_put32be(blk, 0);
    uint32_t sum = 0;
    for (int i = 0; i < 256; i++)
        sum += bo_get32be(blk + 4 * i);
    bo_put32be(blk, 0xffffffffu - sum);
}

static void unixpc_header_tests(void) {
    uint8_t sec[1024];
    memset(sec, 0, sizeof sec);
    memcpy(sec, vhb_186_prefix, sizeof vhb_186_prefix);
    unixpc_vhb_t v;
    const char *why = NULL;
    ok("186 MB header parses", unixpc_parse_vhb(sec, &v, &why) == 0);
    ok("186 MB geometry 1400/16/17",
       v.cyls == 1400 && v.heads == 16 && v.psectrk == 17 && v.sectorsz == 512);
    ok("186 MB slices at 0, 16, 516",
       v.part_start[0] == 0 && v.part_start[1] == 16 && v.part_start[2] == 516 &&
       v.part_start[3] == 0);
    ok("186 MB loader and bad-block records",
       v.loader_blk == 2 && v.loader_len == 23 && v.bbt_blk == 1 && v.bbt_len == 1);
    uint32_t origin = 0, nblocks = 0;
    ok("186 MB slice 2",
       unixpc_slice(&v, 2, &origin, &nblocks, &why) == 0 &&
       origin == 516u * 8 && nblocks == 175072);
    sec[4] ^= 0x01;
    ok("flipped checksum fails", unixpc_parse_vhb(sec, &v, &why) != 0);
    memset(sec, 0, sizeof sec);
    ok("sector 0 without the magic is no label (-ENOENT)",
       unixpc_parse_vhb(sec, &v, &why) == -ENOENT);
    {
        /* heads * psectrk past 16 bits cannot match the 16-bit pseccyl, which
         * is what bounds the disk below 2^32 sectors (unixpc_parse_vhb). */
        uint32_t big[16] = {0};
        vhb_build(sec, 65535, 65535, 2, 1, big, NULL);
        ok("geometry past 16-bit sectors per cylinder fails",
           unixpc_parse_vhb(sec, &v, &why) != 0);
    }

    uint32_t st[16] = {0};
    vhb_build(sec, 32, 4, 17, 1, st, NULL);
    ok("32/4/17 header parses", unixpc_parse_vhb(sec, &v, &why) == 0);
    ok("32/4/17 is not special-cased",
       v.cyls == 32 && v.heads == 4 && v.psectrk == 17 && v.blocks_per_track == 8);

    /* The UNIX PC floppy, as AT&T's SVR4 cpiopc.c (upchead) labels it: 40
     * cylinders, 2 heads, 8 sectors a track, new-style table, slice 1 from
     * track 1.  An even sector count has no spare: all 8 sectors are data,
     * 4 blocks a track. */
    {
        uint32_t fst[16] = {0};
        fst[1] = 1;
        vhb_build(sec, 40, 2, 8, 1, fst, NULL);
        uint32_t fo = 0, fn = 0, flba[2] = {0, 0};
        ok("floppy 40/2/8 label parses, no spare, 4 blocks a track",
           unixpc_parse_vhb(sec, &v, &why) == 0 && v.spare == 0 &&
           v.blocks_per_track == 4);
        ok("floppy slice 1 is tracks 1..79 (316 blocks)",
           unixpc_slice(&v, 1, &fo, &fn, &why) == 0 && fo == 4 && fn == 316);
        ok("floppy: a track's last block uses its last sector (6, 7)",
           unixpc_map_block(&v, 3, flba, &why) == 0 && flba[0] == 6 && flba[1] == 7);
        uint32_t hst[16] = {0};
        vhb_build(sec, 32, 4, 17, 1, hst, NULL);
        ok("Winchester 17 sectors: a spare, so 8 blocks and sector 16 unused",
           unixpc_parse_vhb(sec, &v, &why) == 0 && v.spare == 1 &&
           v.blocks_per_track == 8 &&
           unixpc_map_block(&v, 7, flba, &why) == 0 && flba[1] == 15);
    }

    /* The 67 MB label's geometry and slice starts, built the same way. */
    st[0] = 0; st[1] = 8; st[2] = 633;
    vhb_build(sec, 1024, 8, 17, 1, st, NULL);
    ok("67 MB geometry header parses", unixpc_parse_vhb(sec, &v, &why) == 0);
    ok("67 MB slice 2",
       v.cyls == 1024 && v.heads == 8 && v.psectrk == 17 &&
       unixpc_slice(&v, 2, &origin, &nblocks, &why) == 0 &&
       origin == 633u * 8 && nblocks == 60472);

    uint32_t lba[2];
    unixpc_vhb_t g186 = {0};
    memset(sec, 0, sizeof sec);
    memcpy(sec, vhb_186_prefix, sizeof vhb_186_prefix);
    unixpc_parse_vhb(sec, &g186, &why);
    ok("root block maps to 14588/14589",
       unixpc_map_block(&g186, 516u * 8 + 2737, lba, &why) == 0 &&
       lba[0] == 14588 && lba[1] == 14589);
    vhb_build(sec, 32, 4, 17, 1, NULL, NULL);
    unixpc_parse_vhb(sec, &v, &why);
    ok("32/4/17 block 0 is LBAs 0 and 1",
       unixpc_map_block(&v, 0, lba, &why) == 0 && lba[0] == 0 && lba[1] == 1);
    ok("32/4/17 block 8 is LBA 17 not 16",
       unixpc_map_block(&v, 8, lba, &why) == 0 && lba[0] == 17 && lba[1] == 18);
    ok("one block past the disk fails",
       unixpc_map_block(&v, 32u * 4 * 8, lba, &why) != 0);

    uint32_t ost[16] = {0, 2, 10};
    uint16_t ocnt[16] = {16, 1000, 8};
    vhb_build(sec, 32, 4, 17, 0, ost, ocnt);
    ok("old-style header parses", unixpc_parse_vhb(sec, &v, &why) == 0 && !v.newstyle);
    ok("old-style count that crosses the next start fails",
       unixpc_slice(&v, 1, &origin, &nblocks, &why) != 0);
}

static int write_bbt_image(const char *path, const uint8_t bbt[1024], uint16_t cyls,
                           uint16_t heads) {
    uint8_t sec[1024];
    uint32_t st[16] = {0};
    vhb_build(sec, cyls, heads, 17, 1, st, NULL);
    unixpc_vhb_t v;
    const char *why = NULL;
    if (unixpc_parse_vhb(sec, &v, &why))
        return -1;
    uint64_t bytes = (uint64_t)v.tracks * v.psectrk * 512;
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0666);
    if (fd < 0)
        return -1;
    if (ftruncate(fd, (off_t)bytes) < 0) { close(fd); return -1; }
    uint32_t lba[2];
    if (unixpc_map_block(&v, 1, lba, &why)) { close(fd); return -1; }
    if (pwrite(fd, sec, 1024, 0) != 1024 ||
        pwrite(fd, bbt, 512, (off_t)lba[0] * 512) != 512 ||
        pwrite(fd, bbt + 512, 512, (off_t)lba[1] * 512) != 512) {
        close(fd);
        return -1;
    }
    close(fd);
    return 0;
}

static void unixpc_badblock_tests(void) {
    const char *img = "test_matrix_unixpc_bbt.img";
    uint8_t bbt[1024];
    {
        /* F10: the 3.51 driver holds 127 entries (bb[1..127]).  A full first
         * block linking to a second is not read further -- here the second is
         * garbage, which reading it would refuse -- and the 127 stay in force,
         * as the driver ignores its own overflow report. */
        memset(bbt, 0, sizeof bbt);
        bo_put16be(bbt + 4, 2);   /* next table block: logical block 2 */
        for (int i = 0; i < 127; i++) {
            uint8_t *c = bbt + (i + 1) * 8;
            bo_put16be(c, (uint16_t)(1 + i % 60));   /* cylinder */
            bo_put16be(c + 2, (uint16_t)(i / 60));   /* sector in cylinder */
            bo_put16be(c + 4, (uint16_t)(i + 1));    /* alternate track */
        }
        bbt_checksum(bbt);
        unlink(img);
        int made = write_bbt_image(img, bbt, 70, 2) == 0;
        filsys_edition_t e1 = {0};
        e1.fd = made ? open(img, O_RDONLY) : -1;
        e1.io = &filsys_io_file;
        const char *w1 = NULL;
        int b1 = e1.fd >= 0 ? unixpc_bind(&e1, 0, &w1) : -99;
        if (b1) printf("# bind: %d %s\n", b1, w1 ? w1 : "");
        ok("a full 127-entry bad-block table binds without reading on",
           b1 == 0);
        filsys_io_release(&e1);
        if (e1.fd >= 0)
            close(e1.fd);
        unlink(img);
    }
    {
        /* F11: with no slice named, a refused table is reported with its
         * reason, not only as "no filesystem in any slice". */
        memset(bbt, 0, sizeof bbt);
        for (int i = 0; i < 2; i++) {   /* two bad sectors, one alternate */
            uint8_t *c = bbt + (i + 1) * 8;
            bo_put16be(c, 1);
            bo_put16be(c + 2, (uint16_t)i);
            bo_put16be(c + 4, 3);
        }
        bbt_checksum(bbt);
        unlink(img);
        int made = write_bbt_image(img, bbt, 70, 2) == 0;
        int pfd = made ? open(img, O_RDONLY) : -1;
        int sl = FILSYS_SLICE_NONE;
        const char *pw = NULL;
        int prc = pfd >= 0 ? filsys_label_pick(pfd, NULL, 0, &sl, &pw) : 0;
        ok("an unbindable label says why, with no slice named",
           prc < 0 && pw && strstr(pw, "share one alternate"));
        if (pfd >= 0)
            close(pfd);
        unlink(img);
    }
    {
        /* A label with no bad-block table (length 0) binds, and no sector is
         * remapped. */
        memset(bbt, 0, sizeof bbt);
        unlink(img);
        int made = write_bbt_image(img, bbt, 4, 2) == 0;
        int fd0 = made ? open(img, O_RDWR) : -1;
        uint8_t l0[1024];
        if (fd0 >= 0 && pread(fd0, l0, 1024, 0) == 1024) {
            bo_put16be(l0 + 100, 0);
            vhb_finish(l0);
            made = pwrite(fd0, l0, 1024, 0) == 1024;
        } else {
            made = 0;
        }
        if (fd0 >= 0)
            close(fd0);
        filsys_edition_t e0 = {0};
        e0.fd = made ? open(img, O_RDONLY) : -1;
        e0.io = &filsys_io_file;
        const char *w0 = NULL;
        ok("label with no bad-block table binds",
           e0.fd >= 0 && unixpc_bind(&e0, 0, &w0) == 0);
        filsys_io_release(&e0);
        if (e0.fd >= 0)
            close(e0.fd);
        unlink(img);
    }
    memset(bbt, 0, sizeof bbt);
    /* cyl 0, physical sector 8 (not the label), alternate track 1. */
    bo_put16be(bbt + 6, 1);
    bo_put16be(bbt + 8, 0);
    bo_put16be(bbt + 10, 8);
    bo_put16be(bbt + 12, 1);
    bo_put16be(bbt + 14, 0);
    bbt_checksum(bbt);
    unlink(img);
    if (write_bbt_image(img, bbt, 4, 2)) { ok("bbt image", 0); return; }
    /* Logical block 4 is LBAs 8 and 9.  Spare of track 1 is LBA 33. */
    int fd = open(img, O_RDWR);
    uint8_t bad[512], spare[512];
    memset(bad, 0x11, sizeof bad);
    memset(spare, 0x22, sizeof spare);
    if (fd < 0 || pwrite(fd, bad, 512, 8 * 512) != 512 ||
        pwrite(fd, spare, 512, 33 * 512) != 512)
        ok("bad-block test: the marks are written", 0);
    if (fd >= 0)
        close(fd);

    filsys_edition_t ed = {0};
    ed.fd = open(img, O_RDONLY);
    ed.io = &filsys_io_file;
    const char *why = NULL;
    int rc = unixpc_bind(&ed, 0, &why);
    ok("bad-block table binds", rc == 0);
    uint8_t got[512];
    ok("read of bad sector returns the spare",
       rc == 0 && ed.io->read(&ed, got, 512, 4 * 1024) == 0 && memcmp(got, spare, 512) == 0);
    filsys_io_release(&ed);
    if (ed.fd >= 0)
        close(ed.fd);

    /* nxtind cycle: entry 1 -> 2 -> 1.  The 3.51 driver ignores nxtind
     * (gd.c: "Ignore disk index"), so this table is good. */
    memset(bbt, 0, sizeof bbt);
    bo_put16be(bbt + 6, 2);
    bo_put16be(bbt + 8, 0); bo_put16be(bbt + 10, 1); bo_put16be(bbt + 12, 0); bo_put16be(bbt + 14, 2);
    bo_put16be(bbt + 16, 0); bo_put16be(bbt + 18, 2); bo_put16be(bbt + 20, 1); bo_put16be(bbt + 22, 1);
    bbt_checksum(bbt);
    write_bbt_image(img, bbt, 4, 2);
    ed = (filsys_edition_t){0};
    ed.fd = open(img, O_RDONLY);
    ed.io = &filsys_io_file;
    ok("nxtind cycle is ignored, as the driver ignores nxtind",
       unixpc_bind(&ed, 0, &why) == 0);
    filsys_io_release(&ed);
    if (ed.fd >= 0)
        close(ed.fd);

    /* A table block with no end cell, its cells all naming one sector, that
     * links back to itself: gdldbbtbl adds the sector once, then every cell
     * is a duplicate, its index never reaches the table's size (128), and
     * it reads the block for ever. */
    memset(bbt, 0, sizeof bbt);
    bo_put16be(bbt + 4, 1);   /* next table block: itself (logical block 1) */
    for (int i = 1; i < 128; i++) {
        bo_put16be(bbt + 8 * i, 0);
        bo_put16be(bbt + 8 * i + 2, 8);
        bo_put16be(bbt + 8 * i + 4, 1);
    }
    bbt_checksum(bbt);
    write_bbt_image(img, bbt, 4, 2);
    ed = (filsys_edition_t){0};
    ed.fd = open(img, O_RDONLY);
    ed.io = &filsys_io_file;
    ok("a bad-block table chain that loops is refused (the driver hangs)",
       unixpc_bind(&ed, 0, &why) != 0);
    if (ed.fd >= 0)
        close(ed.fd);

    /* Replacement (cyl 0 track 1 spare, sector 33) is itself listed bad. */
    memset(bbt, 0, sizeof bbt);
    bo_put16be(bbt + 6, 2);
    bo_put16be(bbt + 8, 0); bo_put16be(bbt + 10, 2); bo_put16be(bbt + 12, 1); bo_put16be(bbt + 14, 2);
    bo_put16be(bbt + 16, 0); bo_put16be(bbt + 18, 33); bo_put16be(bbt + 20, 0); bo_put16be(bbt + 22, 0);
    bbt_checksum(bbt);
    write_bbt_image(img, bbt, 4, 2);
    ed = (filsys_edition_t){0};
    ed.fd = open(img, O_RDONLY);
    ed.io = &filsys_io_file;
    ok("replacement that is itself bad fails", unixpc_bind(&ed, 0, &why) != 0);
    if (ed.fd >= 0)
        close(ed.fd);

    /* Two bad sectors on cylinder 0 (8 and 10) sent to one alternate (the
     * spare of track 1): a write to one would overwrite the other. */
    memset(bbt, 0, sizeof bbt);
    bo_put16be(bbt + 6, 2);
    bo_put16be(bbt + 8, 0); bo_put16be(bbt + 10, 8);  bo_put16be(bbt + 12, 1); bo_put16be(bbt + 14, 0);
    bo_put16be(bbt + 16, 0); bo_put16be(bbt + 18, 10); bo_put16be(bbt + 20, 1); bo_put16be(bbt + 22, 0);
    bbt_checksum(bbt);
    write_bbt_image(img, bbt, 4, 2);
    ed = (filsys_edition_t){0};
    ed.fd = open(img, O_RDONLY);
    ed.io = &filsys_io_file;
    ok("two bad sectors sharing one alternate fail", unixpc_bind(&ed, 0, &why) != 0);
    if (ed.fd >= 0)
        close(ed.fd);

    /* Slice 0 starts at track 0: a write through it must not reach the
     * volume home block (sector 0) or the bad-block table (logical block 1). */
    memset(bbt, 0, sizeof bbt);
    bbt_checksum(bbt);
    write_bbt_image(img, bbt, 4, 2);
    ed = (filsys_edition_t){0};
    ed.fd = open(img, O_RDWR);
    ed.io = &filsys_io_file;
    {
        uint8_t z[512];
        memset(z, 0, sizeof z);
        int bound = unixpc_bind(&ed, 0, &why) == 0;
        ok("write onto the label through slice 0 is refused",
           bound && ed.io->write(&ed, z, 512, 0) == -EROFS);
        ok("write onto the bad-block table through slice 0 is refused",
           bound && ed.io->write(&ed, z, 512, 1024) == -EROFS);
        ok("write elsewhere in slice 0 is allowed",
           bound && ed.io->write(&ed, z, 512, 2048) == 0);
        filsys_io_release(&ed);
    }
    if (ed.fd >= 0)
        close(ed.fd);
    unlink(img);
}

static int mkfs_sysv_be(const char *img, uint32_t blocks) {
    int fd = open(img, O_RDWR | O_CREAT | O_TRUNC, 0666);
    if (fd < 0)
        return -1;
    if (ftruncate(fd, (off_t)blocks * 1024) < 0) { close(fd); return -1; }
    filsys_mkfs_opts_t opts;
    memset(&opts, 0, sizeof opts);
    opts.blocks = blocks;
    opts.bsize = 1024;
    opts.arch = "68k";
    uint64_t written = 0;
    const char *err = NULL;
    int rc = filsys_mkfs(FILSYS_SVR2, &filsys_io_file, fd, 0, &opts, &written, &err);
    if (rc == 0 && written && ftruncate(fd, (off_t)written) < 0)
        rc = -1;
    close(fd);
    return rc;
}

static int seed_names(const char *img) {
    filsys_t *fs = NULL;
    if (filsys_open_arch(&fs, FILSYS_SVR2, img, 0, 0, 0, 0, NULL, "68k", 0, NULL, 0, NULL))
        return -1;
    const char *dirs[] = { "/bin", "/etc", "/usr", "/unix", "/UNIX3.51" };
    int rc = 0;
    /* /pad: 16 blocks of a known pattern, right after the root directory
     * (allocation runs up the disk from the i-list, as System V's fsck -s
     * lays the free list), so that on the scattered disk it crosses the
     * spare sectors at the end of the slice's first and second tracks */
    uint8_t pad[16 * 1024];
    for (size_t i = 0; i < sizeof pad; i++)
        pad[i] = (uint8_t)(i * 7 + 3);
    uint32_t pino;
    if (filsys_create(fs, "/pad", S_IFREG | 0644, 0, 0, &pino) ||
        filsys_write(fs, "/pad", pad, sizeof pad, 0) != (ssize_t)sizeof pad)
        rc = -1;
    for (int i = 0; i < 5; i++)
        if (filsys_mkdir(fs, dirs[i], 0755, 0, 0))
            rc = -1;
    if (filsys_close(fs))
        rc = -1;
    return rc;
}

static int scatter_fs(int flat, int disk, const unixpc_vhb_t *v, int slice, uint32_t fsize) {
    uint32_t origin = 0, nblocks = 0;
    const char *why = NULL;
    if (unixpc_slice(v, slice, &origin, &nblocks, &why) || fsize > nblocks)
        return -1;
    uint8_t blk[1024];
    for (uint32_t b = 0; b < fsize; b++) {
        uint32_t lba[2];
        if (unixpc_map_block(v, origin + b, lba, &why))
            return -1;
        if (pread(flat, blk, 1024, (off_t)b * 1024) != 1024)
            return -1;
        if (pwrite(disk, blk, 512, (off_t)lba[0] * 512) != 512 ||
            pwrite(disk, blk + 512, 512, (off_t)lba[1] * 512) != 512)
            return -1;
    }
    return 0;
}

static int make_disk(const char *path, const unixpc_vhb_t *v, const uint8_t sec[1024],
                     const uint8_t *bbt) {
    uint64_t bytes = (uint64_t)v->tracks * v->psectrk * 512;
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0666);
    if (fd < 0)
        return -1;
    if (ftruncate(fd, (off_t)bytes) < 0) { close(fd); return -1; }
    uint8_t fill[512];
    memset(fill, 0xa5, sizeof fill);
    for (uint64_t off = 0; off < bytes; off += 512)
        if (pwrite(fd, fill, 512, (off_t)off) != 512) { close(fd); return -1; }
    uint32_t lba[2];
    const char *why = NULL;
    if (pwrite(fd, sec, 1024, 0) != 1024 || unixpc_map_block(v, v->bbt_blk, lba, &why) ||
        pwrite(fd, bbt, 512, (off_t)lba[0] * 512) != 512 ||
        pwrite(fd, bbt + 512, 512, (off_t)lba[1] * 512) != 512) {
        close(fd);
        return -1;
    }
    return fd;
}

static int root_has(filsys_t *fs, const char *name) {
    filsys_iter_t it;
    if (filsys_dir_seek(fs, filsys_rootino(fs), 0, &it) != 0)
        return 0;
    uint32_t ino; const char *n; uint16_t namlen; uint64_t next;
    int found = 0;
    size_t want = strlen(name);
    while (filsys_dir_next(&it, &ino, &n, &namlen, &next) == 1) {
        if (namlen == want && memcmp(n, name, want) == 0)
            found = 1;
    }
    filsys_dir_release(&it);
    return found;
}

static int tool_out(const char *cmd, char *out, size_t n) {
    snprintf(out, n, "%s", tool_says(cmd));
    return 0;
}

static void unixpc_fs_tests(void) {
    const char *flat = "test_matrix_unixpc_flat.img";
    const char *img = "test_matrix_unixpc.img";
    unlink(flat);
    unlink(img);
    const char *err = NULL;
    filsys_t *dummy = NULL;
    ok("slice= rejects offset",
       filsys_open_disk(&dummy, FILSYS_SVR2, img, 1, 512, 0, 0, NULL, NULL, 0, NULL,
                        0, &err, 2, NULL) == -EINVAL);

    if (mkfs_sysv_be(flat, 80) || seed_names(flat)) {
        ok("unixpc fixture", 0);
        unlink(flat);
        return;
    }
    /* The 2-byte-aligned 68k superblock is a property of the CPU, not of the
     * disk label: mkfs -a 68k writes it, and a flat image opens and is
     * detected with no option. */
    {
        uint8_t fsb[512];
        int ffd = open(flat, O_RDONLY);
        ok("mkfs -a 68k writes magic at 496, s_fsize at 2, s_type at 500",
           ffd >= 0 && pread(ffd, fsb, 512, 512) == 512 &&
           bo_get32be(fsb + 496) == 0xfd187e20u && bo_get32be(fsb + 2) == 80 &&
           bo_get32be(fsb + 500) == 2);
        if (ffd >= 0)
            close(ffd);
        const char *b3 = "test_matrix_3b2.img";
        filsys_mkfs_opts_t o3;
        memset(&o3, 0, sizeof o3);
        o3.arch = "3b2";
        o3.bsize = 1024;
        o3.blocks = 80;
        uint64_t w3 = 0;
        const char *e3 = NULL;
        int fd3 = open(b3, O_RDWR | O_CREAT | O_TRUNC, 0666);
        int made = fd3 >= 0 && ftruncate(fd3, 80 * 1024) == 0 &&
                   filsys_mkfs(FILSYS_SVR2, &filsys_io_file, fd3, 0, &o3, &w3, &e3) == 0;
        ok("mkfs -a 3b2 keeps the 4-byte layout (magic at 504)",
           made && pread(fd3, fsb, 512, 512) == 512 &&
           bo_get32be(fsb + 504) == 0xfd187e20u && bo_get32be(fsb + 4) == 80);
        if (fd3 >= 0)
            close(fd3);
        unlink(b3);
    }
    {
        filsys_t *f68 = NULL;
        ok("flat 68k sysvr2 opens (magic at 496 names the packing)",
           filsys_open(&f68, FILSYS_SVR2, flat, 1, 0, 0, 0, NULL) == 0);
        if (f68) {
            ok("flat 68k root lists UNIX3.51", root_has(f68, "UNIX3.51"));
            filsys_close(f68);
        }
        int dfd = open(flat, O_RDONLY);
        filsys_detect_t det;
        const char *dwhy = NULL;
        ok("flat 68k sysvr2 is autodetected",
           dfd >= 0 && filsys_detect(&det, dfd, 0, 80 * 1024, -1, &dwhy) == 0 &&
           det.edition == FILSYS_SVR2);
        if (dfd >= 0)
            close(dfd);
    }
    uint8_t sec[1024];
    uint32_t st[16] = {0, 0, 20};
    vhb_build(sec, 16, 4, 17, 1, st, NULL);
    unixpc_vhb_t v;
    const char *why = NULL;
    if (unixpc_parse_vhb(sec, &v, &why)) { ok("unixpc disk label", 0); unlink(flat); return; }
    ok("fixture geometry is not 1400/16/17",
       !(v.cyls == 1400 && v.heads == 16 && v.psectrk == 17));
    uint32_t origin = 0, nblocks = 0;
    unixpc_slice(&v, 2, &origin, &nblocks, &why);
    ok("fixture slice does not start at track 0", origin != 0);

    uint8_t bbt[1024];
    memset(bbt, 0, sizeof bbt);
    bo_put32be(bbt, 0xffffffffu);
    int disk = make_disk(img, &v, sec, bbt);
    int flatfd = open(flat, O_RDONLY);
    int scattered = disk >= 0 && flatfd >= 0 && scatter_fs(flatfd, disk, &v, 2, 80) == 0;
    if (flatfd >= 0) close(flatfd);
    if (disk >= 0) close(disk);
    ok("unixpc image scattered", scattered);
    if (!scattered) { unlink(flat); unlink(img); return; }

    filsys_t *fs = NULL;
    int rc = filsys_open_disk(&fs, FILSYS_SVR2, img, 1, 0, 0, 0, NULL, NULL, 0, NULL,
                              0, &err, 2, NULL);
    ok("open read-only through slice 2", rc == 0 && fs);
    if (rc == 0) {
        /* /pad spans blocks past both spares: every byte comes back */
        uint8_t pad[16 * 1024];
        uint32_t pino = 0;
        filsys_inode_t ip;
        int same = filsys_lookup(fs, "/pad", &pino, NULL) == 0 &&
                   filsys_read_inode(fs, pino, &ip) == 0 && ip.addr[9] >= 16 &&
                   filsys_read(fs, "/pad", pad, sizeof pad, 0) == (ssize_t)sizeof pad;
        for (size_t i = 0; same && i < sizeof pad; i++)
            same = pad[i] == (uint8_t)(i * 7 + 3);
        ok("a file across two spare sectors reads back whole", same);
        ok("root lists bin", root_has(fs, "bin"));
        ok("root lists etc", root_has(fs, "etc"));
        ok("root lists usr", root_has(fs, "usr"));
        ok("root lists unix", root_has(fs, "unix"));
        ok("root lists UNIX3.51", root_has(fs, "UNIX3.51"));
        filsys_close(fs);
    }
    ok("flat mount of a unixpc image fails",
       filsys_open(&dummy, FILSYS_SVR2, img, 1, 0, 0, 0, NULL) != 0);

    filsys_edition_t ed = {0};
    ed.fd = open(img, O_RDONLY);
    ed.io = &filsys_io_file;
    ok("bound superblock uses packed offsets",
       unixpc_bind(&ed, 2, &why) == 0);
    if (ed.io_state) {
        uint8_t sb[512];
        uint8_t raw[1024];
        int rd = ed.io->read(&ed, sb, 512, 512);
        uint16_t isize = bo_get16be(sb);
        uint64_t poff = 0, plen = 0;
        ed.io->span(&ed, &poff, &plen);
        ssize_t n = pread(ed.fd, raw, sizeof raw,
                          (off_t)(poff + 512 + (uint64_t)isize * 1024));
        ok("packed magic at 496, s_fsize at 2, s_type 2 at 500",
           rd == 0 && bo_get32be(sb + 496) == 0xfd187e20u &&
           bo_get32be(sb + 2) == 80 && bo_get32be(sb + 500) == 2);
        ok("linear superblock-plus-isize offset lacks the names",
           n < 0 || !contains(raw, (size_t)n, "UNIX3.51"));
        filsys_io_release(&ed);
    }
    if (ed.fd >= 0)
        close(ed.fd);

    char cmd[512], out[4096];
    snprintf(cmd, sizeof cmd, "./fsck.filsys -n -v sysvr2 -S 2 %s 2>&1", img);
    tool_out(cmd, out, sizeof out);
    ok("fsck -n reports no errors", strstr(out, "errors=0") != NULL);
    snprintf(cmd, sizeof cmd, "./fsck.filsys -n %s 2>&1", img);
    tool_out(cmd, out, sizeof out);
    ok("fsck with no options finds slice 2 and reports no errors",
       strstr(out, "(slice 2)") && strstr(out, "errors=0"));
    if (access("./mount.filsys", X_OK) == 0) {   /* built only with FUSE */
        snprintf(cmd, sizeof cmd, "./mount.filsys -c %s >/dev/null 2>&1; echo rc=$?", img);
        tool_out(cmd, out, sizeof out);
        ok("mount -c with no options finds slice 2", strstr(out, "rc=0") != NULL);
    } else {
        skip("mount -c finds a slice", "mount.filsys is not built (no FUSE)");
    }
    snprintf(cmd, sizeof cmd, "./mount.filsys -o slice=1 -c %s 2>&1; echo rc=$?", img);
    tool_out(cmd, out, sizeof out);
    ok("mount -c on an empty slice fails", strstr(out, "rc=0") == NULL);
    snprintf(cmd, sizeof cmd, "./fsck.filsys -n -S 2 %s 2>&1; echo rc=$?", flat);
    tool_out(cmd, out, sizeof out);
    ok("fsck -S on an image with no label fails",
       strstr(out, "no disk label") && strstr(out, "rc=0") == NULL);
    snprintf(cmd, sizeof cmd, "./findfs.filsys %s 2>&1", img);
    tool_out(cmd, out, sizeof out);
    ok("findfs reads the label and prints sysvr2 and slice=2",
       strstr(out, "unixpc disk label") && strstr(out, "sysvr2") &&
       strstr(out, "-o slice=2"));
    unlink(flat);
    unlink(img);
}

static void unixpc_rw_tests(void) {
    const char *flat1 = "test_matrix_unixpc_f1.img";
    const char *flat2 = "test_matrix_unixpc_f2.img";
    const char *img = "test_matrix_unixpc_rw.img";
    unlink(flat1); unlink(flat2); unlink(img);
    if (mkfs_sysv_be(flat1, 80) || mkfs_sysv_be(flat2, 80) ||
        0) {
        ok("unixpc rw fixture", 0);
        unlink(flat1); unlink(flat2);
        return;
    }
    uint8_t sec[1024];
    uint32_t st[16] = {0, 4, 20};
    vhb_build(sec, 16, 4, 17, 1, st, NULL);
    unixpc_vhb_t v;
    const char *why = NULL;
    if (unixpc_parse_vhb(sec, &v, &why)) { ok("unixpc rw label", 0); return; }

    /* Bad sector: first half of slice 2's logical block 0.  Alternate is the
     * spare of the next head on that cylinder; altblk is the absolute track
     * (gdhd.c: cyl = altblk / heads). */
    uint32_t origin = 0, nblocks = 0;
    unixpc_slice(&v, 2, &origin, &nblocks, &why);
    uint32_t lba[2];
    unixpc_map_block(&v, origin, lba, &why);
    uint32_t bad_lba = lba[0];
    uint32_t cyl = bad_lba / v.pseccyl;
    uint16_t badblk = (uint16_t)(bad_lba % v.pseccyl);
    uint16_t alt = (uint16_t)(cyl * v.heads + 1);
    uint32_t alt_lba = (uint32_t)alt * v.psectrk + (v.psectrk - 1);
    uint8_t bbt[1024];
    memset(bbt, 0, sizeof bbt);
    bo_put16be(bbt + 6, 1);
    bo_put16be(bbt + 8, (uint16_t)cyl);
    bo_put16be(bbt + 10, badblk);
    bo_put16be(bbt + 12, alt);
    bbt_checksum(bbt);

    int disk = make_disk(img, &v, sec, bbt);
    int f1 = open(flat1, O_RDONLY), f2 = open(flat2, O_RDONLY);
    int okscatter = disk >= 0 && f1 >= 0 && f2 >= 0 &&
                    scatter_fs(f1, disk, &v, 1, 80) == 0 &&
                    scatter_fs(f2, disk, &v, 2, 80) == 0;
    if (f1 >= 0) close(f1);
    if (f2 >= 0) close(f2);
    if (disk >= 0) {
        uint8_t mark[512];
        memset(mark, 0x5a, sizeof mark);
        if (pwrite(disk, mark, 512, (off_t)bad_lba * 512) != 512)
            ok("bad-sector test: the mark is written", 0);
        close(disk);
    }
    ok("unixpc rw image", okscatter);
    if (!okscatter) { unlink(flat1); unlink(flat2); unlink(img); return; }

    const char *err = NULL;
    filsys_t *fs = NULL;
    int rc = filsys_open_disk(&fs, FILSYS_SVR2, img, 0, 0, 0, 0, NULL, NULL, 0, NULL,
                              0, &err, 2, NULL);
    ok("unixpc read-write open", rc == 0);
    if (rc == 0) {
        char payload[] = "hello unixpc";
        ok("unixpc create", filsys_create(fs, "/hello", 0644, 0, 0, NULL) == 0);
        ok("unixpc write",
           filsys_write(fs, "/hello", payload, sizeof payload, 0) == (ssize_t)sizeof payload);
        char back[32];
        memset(back, 0, sizeof back);
        ok("unixpc read back",
           filsys_read(fs, "/hello", back, sizeof payload, 0) == (ssize_t)sizeof payload &&
           memcmp(back, payload, sizeof payload) == 0);

        pid_t pid = fork();
        if (pid == 0) {
            filsys_t *fs2 = NULL;
            _exit(filsys_open_disk(&fs2, FILSYS_SVR2, img, 0, 0, 0, 0, NULL, NULL, 0,
                                   NULL, 0, &err, 2, NULL) == -EBUSY ? 0 : 1);
        }
        int stt = 0;
        if (pid > 0)
            waitpid(pid, &stt, 0);
        ok("second read-write open of the same slice returns -EBUSY",
           pid > 0 && WIFEXITED(stt) && WEXITSTATUS(stt) == 0);

        filsys_t *other = NULL;
        ok("two slices both succeed",
           filsys_open_disk(&other, FILSYS_SVR2, img, 0, 0, 0, 0, NULL, NULL, 0,
                            NULL, 0, &err, 1, NULL) == 0);
        if (other)
            filsys_close(other);
        filsys_close(fs);
    }

    disk = open(img, O_RDONLY);
    int spares_ok = disk >= 0;
    for (uint32_t t = 0; spares_ok && t < v.tracks; t++) {
        uint32_t spare = t * v.psectrk + (v.psectrk - 1);
        if (spare == alt_lba)
            continue; /* checked after the alternate write */
        uint8_t b;
        if (pread(disk, &b, 1, (off_t)spare * 512) != 1 || b != 0xa5)
            spares_ok = 0;
    }
    ok("spare sectors stay 0xa5", spares_ok);
    if (disk >= 0) close(disk);

    filsys_edition_t ed = {0};
    ed.fd = open(img, O_RDWR);
    ed.io = &filsys_io_file;
    rc = unixpc_bind(&ed, 2, &why);
    uint8_t pat[512];
    memset(pat, 0x3c, sizeof pat);
    ok("bad-sector write is accepted",
       rc == 0 && ed.io->write(&ed, pat, 512, 0) == 0);
    filsys_io_release(&ed);
    if (ed.fd >= 0) close(ed.fd);
    disk = open(img, O_RDONLY);
    uint8_t gotb[512], gota[512];
    int nb = disk >= 0 && pread(disk, gotb, 512, (off_t)bad_lba * 512) == 512;
    int na = disk >= 0 && pread(disk, gota, 512, (off_t)alt_lba * 512) == 512;
    if (disk >= 0) close(disk);
    int bad_same = 1, alt_new = 1;
    for (int i = 0; i < 512; i++) {
        if (gotb[i] != 0x5a) bad_same = 0;
        if (gota[i] != 0x3c) alt_new = 0;
    }
    ok("bad physical sector is unchanged", nb && bad_same);
    ok("write landed in the alternate", na && alt_new);

    unlink(flat1); unlink(flat2); unlink(img);
}

static void unixpc_image_env(void) {
    const char *path = getenv("FILSYS_UNIXPC_IMAGE");
    if (!path || !path[0]) {
        skip("a real UNIX PC image", "FILSYS_UNIXPC_IMAGE names none");
        return;
    }
    int fd = open(path, O_RDONLY);
    if (fd < 0) { ok("unixpc image opens", 0); return; }
    uint8_t sec[1024];
    if (read(fd, sec, 1024) != 1024) { ok("unixpc image label", 0); close(fd); return; }
    close(fd);
    unixpc_vhb_t v;
    const char *why = NULL;
    if (unixpc_parse_vhb(sec, &v, &why)) { ok("unixpc image label parses", 0); return; }
    uint32_t origin = 0, nblocks = 0;
    if (unixpc_slice(&v, 2, &origin, &nblocks, &why)) {
        ok("unixpc image slice 2", 0);
        return;
    }
    const char *err = NULL;
    filsys_t *fs = NULL;
    if (filsys_open_disk(&fs, FILSYS_SVR2, path, 1, 0, 0, 0, NULL, NULL, 0, NULL,
                         0, &err, 2, NULL)) {
        ok("unixpc image filesystem", 0);
        return;
    }
    filsys_statfs_t st;
    filsys_inode_t ip;
    int st_ok = filsys_statfs(fs, &st) == 0;
    int ino_ok = filsys_read_inode(fs, 2, &ip) == 0;
    ok("slice 2 length equals s_fsize", st_ok && st.blocks == nblocks);
    ok("inode 2 is a directory 0x41ff", ino_ok && (ip.mode & 0xffff) == 0x41ff);
    ok("image root has bin", root_has(fs, "bin"));
    ok("image root has etc", root_has(fs, "etc"));
    ok("image root has usr", root_has(fs, "usr"));
    ok("image root has unix", root_has(fs, "unix"));
    ok("image root has UNIX3.51", root_has(fs, "UNIX3.51"));
    filsys_close(fs);
    ok("flat mount of the unixpc image fails",
       filsys_open(&fs, FILSYS_SVR2, path, 1, 0, 0, 0, NULL) != 0);

    /* Its loader, taken out through the track map and written back by
     * disklabel.filsys -b with the image's geometry and slices: the same
     * home block fields 14 to 101 (geometry, flags, slices, reserved-area
     * map) and the same bad-block table and loader blocks. */
    if (v.loader_len == 0) {
        skip("unixpc rebuild with its loader", "the image has no loader");
        return;
    }
    const char *ldr = "test_matrix_unixpc_loader.bin", *re = "test_matrix_unixpc_reload.img";
    uint32_t bpt = v.blocks_per_track, total = v.loader_blk + v.loader_len;
    uint8_t *orig = malloc((size_t)total * 1024);
    fd = open(path, O_RDONLY);
    int got = orig && fd >= 0;
    for (uint32_t b = 0; got && b < total; b++)
        got = pread(fd, orig + (size_t)b * 1024, 1024,
                    ((off_t)(b / bpt) * v.psectrk + 2 * (b % bpt)) * 512) == 1024;
    if (fd >= 0)
        close(fd);
    FILE *lf = got ? fopen(ldr, "wb") : NULL;
    got = lf && fwrite(orig + (size_t)v.loader_blk * 1024, 1024, v.loader_len, lf) == v.loader_len;
    if (lf && fclose(lf))
        got = 0;
    char cmd[1024], out[1024];
    int len = snprintf(cmd, sizeof cmd, "rm -f %s; ./disklabel.filsys -t unixpc -g %u/%u/%u",
                       re, v.cyls, v.heads, v.psectrk);
    for (int i = 1; i < UNIXPC_NSLICE; i++)
        if (v.part_start[i])
            len += snprintf(cmd + len, sizeof cmd - (size_t)len, " -s %d:%ut", i, v.part_start[i]);
    snprintf(cmd + len, sizeof cmd - (size_t)len, " -b %s %s >/dev/null 2>&1; echo rc=$?", ldr, re);
    tool_out(cmd, out, sizeof out);
    got = got && strstr(out, "rc=0");
    uint8_t *mine = malloc((size_t)total * 1024);
    fd = open(re, O_RDONLY);
    for (uint32_t b = 0; got && mine && b < total; b++)
        got = pread(fd, mine + (size_t)b * 1024, 1024,
                    ((off_t)(b / bpt) * v.psectrk + 2 * (b % bpt)) * 512) == 1024;
    if (fd >= 0)
        close(fd);
    /* a real table may list bad sectors; the rebuilt one is empty */
    int bbt_empty = 1;
    for (uint32_t k = 4; got && v.bbt_len && k < 1024; k++)
        bbt_empty &= orig[(size_t)v.bbt_blk * 1024 + k] == 0;
    ok("unixpc image: disklabel.filsys -b rebuilds its home block fields 14-101 and loader",
       got && mine && !memcmp(orig + 14, mine + 14, 88) &&
       !memcmp(orig + (size_t)v.loader_blk * 1024, mine + (size_t)v.loader_blk * 1024,
               (size_t)v.loader_len * 1024));
    ok("unixpc image: and its bad-block table, if empty",
       got && mine && (!v.bbt_len || !bbt_empty ||
                       !memcmp(orig + (size_t)v.bbt_blk * 1024, mine + (size_t)v.bbt_blk * 1024, 1024)));
    free(orig);
    free(mine);
    unlink(ldr);
    unlink(re);
}

/* A blank labelled disk: the volume home block in sector 0, no loader and no
 * bad-block table, the rest zero.  starts[] are slice start tracks. */
static int make_blank_unixpc(const char *path, uint16_t cyls, uint16_t heads,
                             uint16_t psectrk, const uint32_t starts[16]) {
    uint8_t sec[1024];
    vhb_build(sec, cyls, heads, psectrk, 1, starts, NULL);
    memset(sec + 90, 0, 12);          /* no loader, no bad-block table */
    vhb_finish(sec);
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0666);
    if (fd < 0)
        return -1;
    int rc = ftruncate(fd, (off_t)cyls * heads * psectrk * 512) == 0 &&
             pwrite(fd, sec, 1024, 0) == 1024 ? 0 : -1;
    close(fd);
    return rc;
}

/* mkfs, fsck and a write, end to end, through a slice: what a UNIX PC user
 * does with a fresh floppy or hard disk. */
static void unixpc_mkfs_one(const char *what, const char *img, uint16_t cyls,
                            uint16_t heads, uint16_t psectrk,
                            const uint32_t starts[16], int slice) {
    char cmd[512], out[4096], label[160];
    unlink(img);
    if (make_blank_unixpc(img, cyls, heads, psectrk, starts)) {
        snprintf(label, sizeof label, "%s: blank label", what);
        ok(label, 0);
        return;
    }
    snprintf(cmd, sizeof cmd,
             "./mkfs.filsys -v sysvr2 -a 3b1 -B 1024 -S %d %s 2>&1; echo rc=$?", slice, img);
    tool_out(cmd, out, sizeof out);
    snprintf(label, sizeof label, "%s: mkfs -a 3b1 -S %d", what, slice);
    ok(label, strstr(out, "rc=0") != NULL);

    /* the 3B1's mkfs -a defaults (its mkfsdflt and mkfs.c): s_dinfo[0], the
     * gap, 1, or 2 on a floppy; s_dinfo[1], the cylinder, (sectors per track,
     * even) * heads; one inode for every four 1K blocks.  The 68k superblock:
     * s_time at 414. */
    uint16_t gap = unixpc_floppy_geometry(cyls, heads, psectrk) ? 2 : 1;
    {
        filsys_edition_t ed = {0};
        const char *bwhy = NULL;
        uint8_t sb[512];
        ed.fd = open(img, O_RDONLY);
        ed.io = &filsys_io_file;
        int got = ed.fd >= 0 && filsys_label_bind(&ed, slice, &bwhy) == 0 &&
                  ed.io->read(&ed, sb, 512, 512) == 0;
        uint32_t fsize = got ? bo_get32be(sb + 2) : 0;
        snprintf(label, sizeof label, "%s: s_dinfo is the 3B1's (%u, %u), inodes fsize/4",
                 what, gap, (unsigned)((psectrk & ~1u) * heads));
        ok(label, got && bo_get16be(sb + 418) == gap &&
                  bo_get16be(sb + 420) == (uint16_t)((psectrk & ~1u) * heads) &&
                  bo_get16be(sb + 0) == fsize / 64 + 2);
        filsys_io_release(&ed);
        if (ed.fd >= 0)
            close(ed.fd);
    }

    snprintf(cmd, sizeof cmd, "./fsck.filsys -n %s 2>&1", img);
    tool_out(cmd, out, sizeof out);
    char want[32];
    snprintf(want, sizeof want, "(slice %d)", slice);
    snprintf(label, sizeof label, "%s: fsck with no options finds slice %d, clean",
             what, slice);
    ok(label, strstr(out, want) && strstr(out, "errors=0"));

    filsys_t *fs = NULL;
    const char *err = NULL;
    int wrote = 0;
    if (filsys_open_disk(&fs, FILSYS_SVR2, img, 0, 0, 0, 0, NULL, NULL, 0, NULL,
                         1, &err, slice, NULL) == 0) {
        uint32_t fino = 0;
        static const char text[] = "written through the slice map\n";
        wrote = filsys_create(fs, "/hello", 0644, 0, 0, &fino) == 0 &&
                filsys_write(fs, "/hello", text, sizeof text - 1, 0) == (ssize_t)(sizeof text - 1);
        filsys_close(fs);
    }
    snprintf(label, sizeof label, "%s: create and write a file in slice %d", what, slice);
    ok(label, wrote);

    snprintf(cmd, sizeof cmd, "./fsck.filsys -n %s 2>&1", img);
    tool_out(cmd, out, sizeof out);
    snprintf(label, sizeof label, "%s: fsck still clean after the write", what);
    ok(label, strstr(out, "errors=0") != NULL);

    fs = NULL;
    char back[64] = "";
    if (filsys_open_disk(&fs, FILSYS_SVR2, img, 1, 0, 0, 0, NULL, NULL, 0, NULL,
                         1, &err, slice, NULL) == 0) {
        (void)filsys_read(fs, "/hello", back, sizeof back - 1, 0);
        filsys_close(fs);
    }
    snprintf(label, sizeof label, "%s: the file reads back", what);
    ok(label, strncmp(back, "written through the slice map", 29) == 0);
    unlink(img);
}

static void unixpc_mkfs_tests(void) {
    uint32_t fst[16] = {0};
    fst[1] = 1;                       /* AT&T's floppy: slice 1 from track 1 */
    unixpc_mkfs_one("floppy 40/2/8", "test_matrix_unixpc_fd.img", 40, 2, 8, fst, 1);
    uint32_t hst[16] = {0};
    hst[1] = 8;
    hst[2] = 40;                      /* swap at 8, the filesystem from 40 */
    unixpc_mkfs_one("disk 32/4/17", "test_matrix_unixpc_hd.img", 32, 4, 17, hst, 2);
}

/* A pattern file of n bytes for disklabel.filsys -b. */
static int boot_file(const char *path, uint32_t n, uint8_t seed) {
    FILE *f = fopen(path, "wb");
    if (!f)
        return -1;
    for (uint32_t i = 0; i < n; i++)
        putc((int)(uint8_t)(i * 7u + seed + (i >> 10)), f);
    return fclose(f);
}

static int boot_byte_ok(const uint8_t *b, uint32_t off, uint32_t n, uint8_t seed) {
    for (uint32_t i = 0; i < n; i++)
        if (b[i] != (uint8_t)((off + i) * 7u + seed + ((off + i) >> 10)))
            return 0;
    return 1;
}

/* disklabel.filsys -b: boot code where each kind of label keeps it.  The
 * UNIX PC loader goes after the bad-block table in whole blocks through the
 * track map (spares skipped) and must end before the first slice; an MBR's
 * code is the first 446 bytes of sector 0 (or a whole boot sector with its
 * signature); 2.11BSD's is sector 0. */
static void boot_code_tests(void) {
    const char *img = "test_matrix_boot.img", *bf = "test_matrix_boot.bin";
    char cmd[512], out[2048];
    struct { const char *args; uint32_t n; int want; const char *what; } c[] = {
        { "-d seagate4051", 23 * 1024 - 100, 1, "seagate4051: a 23K loader from block 2" },
        { "-d seagate4051", 38 * 1024, 1, "seagate4051: a loader to the last block before slice 1" },
        { "-d seagate4051", 38 * 1024 + 1, 0, "seagate4051: one byte more is refused" },
        { "-d FDsl", 27 * 1024, 1, "FDsl: a loader from block 1 up to track 7" },
        { "-d FDnl", 4 * 1024, 0, "FDnl: a 4K loader does not fit before track 1" },
        { "-t mbr -s 1:63:1000", 446, 1, "mbr: 446 bytes of boot code" },
        { "-t mbr -s 1:63:1000", 447, 0, "mbr: 447 bytes refused" },
        { "-t vtoc -g 100/4/17", 300, 1, "vtoc: boot code in the MBR" },
        { "-t bsd211 -s 0:0:2000", 512, 1, "bsd211: a 512-byte boot block in sector 0" },
        { "-t bsd211 -s 0:0:2000", 513, 0, "bsd211: 513 bytes refused" },
    };
    for (size_t k = 0; k < sizeof c / sizeof c[0]; k++) {
        uint8_t seed = (uint8_t)(k * 13 + 1);
        unlink(img);
        int fdi = open(img, O_RDWR | O_CREAT | O_TRUNC, 0666);
        if (fdi >= 0) {
            if (ftruncate(fdi, 40L * 1024 * 1024) != 0) { /* sized by the label */ }
            close(fdi);
        }
        boot_file(bf, c[k].n, seed);
        snprintf(cmd, sizeof cmd, "./disklabel.filsys %s -b %s %s 2>&1; echo rc=$?",
                 c[k].args, bf, img);
        tool_out(cmd, out, sizeof out);
        int wrote = strstr(out, "rc=0") != NULL;
        if (!c[k].want) {
            ok(c[k].what, !wrote);
            continue;
        }
        uint8_t *d = malloc(64 * 1024);
        fdi = open(img, O_RDONLY);
        int good = wrote && d && fdi >= 0 && pread(fdi, d, 64 * 1024, 0) == 64 * 1024;
        if (good && !strncmp(c[k].args, "-d", 2)) {
            filsys_label_t lab;
            const char *why = NULL;
            good = filsys_label_read(fdi, NULL, &lab, &why) == 0 && lab.floppy == (c[k].args[3] == 'F');
            uint32_t spt = lab.sects, bpt = spt / 2, first = bo_get32be(d + 96) ? 2 : 1;
            good = good && bo_get32be(d + 90) == first &&
                   bo_get16be(d + 94) == (c[k].n + 1023) / 1024 &&
                   lab.bootat == first && lab.bootlen == (c[k].n + 1023) / 1024 * 1024;
            for (uint32_t off = 0; good && off < c[k].n; off += 1024) {
                uint32_t blk = first + off / 1024, n = c[k].n - off < 1024 ? c[k].n - off : 1024;
                good = boot_byte_ok(d + ((blk / bpt) * spt + 2 * (blk % bpt)) * 512, off, n, seed);
            }
            good = good && strstr(out, "loader: ");
        } else if (good) {
            good = boot_byte_ok(d, 0, c[k].n, seed);
            if (strstr(c[k].args, "mbr") || strstr(c[k].args, "vtoc"))
                good = good && bo_get16le(d + 510) == 0xAA55 && d[446 + 4] == 99;
        }
        if (fdi >= 0)
            close(fdi);
        free(d);
        ok(c[k].what, good);
    }
    /* a whole boot sector with its signature: its code, the label's table */
    unlink(img);
    boot_file(bf, 512, 5);
    {
        FILE *f = fopen(bf, "r+b");
        if (f) { fseek(f, 510, SEEK_SET); putc(0x55, f); putc(0xAA, f); fclose(f); }
    }
    ok("mbr: the image is a megabyte", set_size(img, 1048576) == 0);
    snprintf(cmd, sizeof cmd, "./disklabel.filsys -t mbr -s 1:63:1000 -b %s %s "
             ">/dev/null 2>&1; echo rc=$?", bf, img);
    tool_out(cmd, out, sizeof out);
    uint8_t d[512];
    int fdi = open(img, O_RDONLY);
    int good = strstr(out, "rc=0") && fdi >= 0 && pread(fdi, d, 512, 0) == 512 &&
               boot_byte_ok(d, 0, 446, 5) && bo_get32le(d + 446 + 8) == 63 && d[510] == 0x55;
    if (fdi >= 0)
        close(fdi);
    ok("mbr: a 512-byte boot sector gives its code, and the label its table", good);
    /* the boot code survives a relabel without -b, and -b needs -t or -d */
    snprintf(cmd, sizeof cmd, "./disklabel.filsys -t mbr -s 1:63:1500 %s >/dev/null 2>&1; "
             "./disklabel.filsys -b %s %s 2>&1; echo rc=$?", img, bf, img);
    tool_out(cmd, out, sizeof out);
    fdi = open(img, O_RDONLY);
    good = fdi >= 0 && pread(fdi, d, 512, 0) == 512 && boot_byte_ok(d, 0, 446, 5) &&
           bo_get32le(d + 446 + 12) == 1500;
    if (fdi >= 0)
        close(fdi);
    ok("mbr: a relabel without -b keeps the boot code", good);
    ok("-b without -t or -d is refused", strstr(out, "need -t or -d") && strstr(out, "rc=1"));
    unlink(img);
    unlink(bf);

    /* 2.11BSD: a relabel keeps the drive's type, names and data, as the
     * real RP06 root disk of prebsd showed: d_npartitions is the last
     * partition used plus one, d_secperunit the geometry's sectors though
     * the image is shorter, and the image keeps its length. */
    ok("bsd211: the image is shorter than its geometry", set_size(img, 3950 * 512) == 0);
    snprintf(cmd, sizeof cmd, "./disklabel.filsys -t bsd211 -g 100/4/10 "
             "-s 0:0:3000:5 -s 1:3000:900:1 %s >/dev/null 2>&1; echo rc=$?", img);
    tool_out(cmd, out, sizeof out);
    fdi = open(img, O_RDWR);
    uint8_t l[512];
    good = strstr(out, "rc=0") && fdi >= 0 && pread(fdi, l, 512, 512) == 512 &&
           bo_get16le(l + 114) == 2 && bo_get32me(l + 48) == 4000;
    if (good) {                            /* a drive's own fields */
        l[4] = 2;
        memcpy(l + 6, "RD54\0\0", 6);
        memcpy(l + 22, "DEFAULT", 7);
        bo_put16le(l + 58, 3600);
        bo_put16le(l + 60, 1);
        good = pwrite(fdi, l, 512, 512) == 512;
    }
    if (fdi >= 0)
        close(fdi);
    ok("bsd211: d_npartitions to the last partition, d_secperunit the geometry's", good);
    snprintf(cmd, sizeof cmd, "./disklabel.filsys -t bsd211 -g 100/4/10 -s 0:0:3500:5 %s "
             ">/dev/null 2>&1; echo rc=$?", img);
    tool_out(cmd, out, sizeof out);
    struct stat st;
    fdi = open(img, O_RDONLY);
    good = strstr(out, "rc=0") && fdi >= 0 && pread(fdi, l, 512, 512) == 512 &&
           fstat(fdi, &st) == 0 && st.st_size == 3950 * 512 &&
           l[4] == 2 && !memcmp(l + 6, "RD54", 4) && !memcmp(l + 22, "DEFAULT", 7) &&
           bo_get16le(l + 58) == 3600 && bo_get16le(l + 60) == 1 &&
           bo_get16le(l + 114) == 1 && bo_get32me(l + 120) == 3500 && bo_get32me(l + 124) == 0;
    uint16_t x = 0;
    for (int i = 0; i < 120 + 12; i += 2)
        x ^= bo_get16le(l + i);
    if (fdi >= 0)
        close(fdi);
    ok("bsd211: a relabel keeps the drive's type, names and data, and the image's length",
       good && x == 0);
    unlink(img);
}

/* UNIX PC floppies, made as iv(1M) and fdfmt make them: a description of
 * type FD (usr/lib/iv FDnl, FD10nl, FD18nl, FD19nl) gives 40 cylinders, one or
 * two heads, 8 or 10 sectors, the name "Floppy", no density flag, and slice 1
 * from track 1; fdfmt then runs mkfs on slice 1, which takes a gap of 2.  So
 * disklabel.filsys -t unixpc with a floppy's geometry and no slice, then
 * mkfs -S 1; the floppy is then found and checked with no options. */
static void unixpc_floppy_tests(void) {
    static const struct { uint16_t heads, sects; } fd[] = { {2, 8}, {2, 10}, {1, 8}, {1, 10} };
    const char *img = "test_matrix_unixpc_fdiv.img";
    char cmd[512], out[4096], what[160];
    for (size_t k = 0; k < sizeof fd / sizeof fd[0]; k++) {
        uint32_t secs = 40u * fd[k].heads * fd[k].sects;
        unlink(img);
        int fdi = open(img, O_RDWR | O_CREAT | O_TRUNC, 0666);
        int sized = fdi >= 0 && ftruncate(fdi, (off_t)secs * 512) == 0;
        if (fdi >= 0)
            close(fdi);
        snprintf(cmd, sizeof cmd,
                 "./disklabel.filsys -t unixpc -g 40/%u/%u %s >/dev/null 2>&1 && "
                 "./mkfs.filsys -v sysvr2 -a 68k -B 1024 -S 1 %s >/dev/null 2>&1; echo rc=$?",
                 fd[k].heads, fd[k].sects, img, img);
        tool_out(cmd, out, sizeof out);
        int made = sized && strstr(out, "rc=0") != NULL;

        uint8_t vhb[1024], sb[512];
        fdi = open(img, O_RDONLY);
        int rd = fdi >= 0 && pread(fdi, vhb, sizeof vhb, 0) == (ssize_t)sizeof vhb &&
                 pread(fdi, sb, sizeof sb, (off_t)fd[k].sects * 512 + 512) == (ssize_t)sizeof sb;
        filsys_label_t lab;
        const char *why = NULL;
        int isfd = fdi >= 0 && filsys_label_read(fdi, NULL, &lab, &why) == 0 && lab.floppy;
        if (fdi >= 0)
            close(fdi);
        uint32_t blocks = (40u * fd[k].heads - 1) * fd[k].sects / 2;   /* track 1 on, 1K */
        snprintf(what, sizeof what, "floppy 40/%u/%u: iv's label (Floppy, no density "
                 "flag, slice 1 from track 1) and mkfs -S 1 (gap 2, %u blocks)",
                 fd[k].heads, fd[k].sects, blocks);
        ok(what, made && rd && isfd && !memcmp(vhb + 8, "Floppy", 6) && vhb[22] == 0x08 &&
                 bo_get32be(vhb + 30) == 1 && bo_get32be(vhb + 34) == 0 &&
                 bo_get32be(sb + 496) == 0xfd187e20u && bo_get32be(sb + 2) == blocks &&
                 bo_get16be(sb + 418) == 2 && bo_get16be(sb + 420) == fd[k].sects * fd[k].heads);

        snprintf(cmd, sizeof cmd, "./findfs.filsys %s 2>&1; ./fsck.filsys -n %s 2>&1", img, img);
        tool_out(cmd, out, sizeof out);
        snprintf(what, sizeof what, "floppy 40/%u/%u: found and checked with no options",
                 fd[k].heads, fd[k].sects);
        ok(what, strstr(out, "unixpc disk label (floppy)") && strstr(out, "slice 1") &&
                 strstr(out, "(slice 1)") && strstr(out, "errors=0"));
    }
    /* Every description iv ships, by disklabel.filsys -d: the home block iv
     * writes (its name, NEWPARTTAB and the density flags, an empty bad-block
     * table at block 1 on a 17-sector disk) read back as that description
     * or its twin; and on the floppies and one Winchester, mkfs -S in the
     * last slice and fsck with no options. */
    for (int i = 0; i < (int)(sizeof unixpc_iv / sizeof unixpc_iv[0]); i++) {
        const unixpc_iv_t *d = &unixpc_iv[i];
        int last = d->start[2] ? 3 : d->start[1] ? 2 : 1;
        int full = d->floppy || !strcmp(d->desc, "miniscribe3212");
        unlink(img);
        snprintf(cmd, sizeof cmd, "./disklabel.filsys -d %s %s 2>&1", d->desc, img);
        tool_out(cmd, out, sizeof out);
        last_line(out);
        uint8_t vhb[1024], bbt[1024];
        int fdi = open(img, O_RDONLY);
        int rd = fdi >= 0 && pread(fdi, vhb, sizeof vhb, 0) == (ssize_t)sizeof vhb &&
                 pread(fdi, bbt, sizeof bbt, 1024) == (ssize_t)sizeof bbt;
        struct stat st;
        int sized = fdi >= 0 && fstat(fdi, &st) == 0 &&
                    st.st_size == (off_t)d->cyls * d->heads * d->sects * 512;
        if (fdi >= 0)
            close(fdi);
        const unixpc_iv_t *twin = NULL;
        for (int k = 0; k < (int)(sizeof unixpc_iv / sizeof unixpc_iv[0]); k++) {
            char want[64];
            snprintf(want, sizeof want, "-d %s ", unixpc_iv[k].desc);
            if (strstr(out, want))
                twin = &unixpc_iv[k];
        }
        int bbt_ok = d->bbt ? bo_get32be(vhb + 96) == 1 && bo_get16be(vhb + 100) == 1 &&
                              bo_get32be(bbt) == 0xffffffffu && bo_get32be(bbt + 8) == 0
                            : bo_get16be(vhb + 100) == 0;
        snprintf(what, sizeof what, "iv %s: -d writes its home block and reads back as it", d->desc);
        ok(what, rd && sized && !memcmp(vhb + 8, d->name, strlen(d->name)) &&
                 vhb[22] == (0x08 | d->flags) && bo_get16be(vhb + 14) == d->cyls &&
                 bo_get32be(vhb + 30) == d->start[0] && bo_get32be(vhb + 34) == d->start[1] &&
                 bbt_ok && twin && twin->cyls == d->cyls && twin->heads == d->heads &&
                 twin->sects == d->sects && !strcmp(twin->name, d->name) &&
                 !memcmp(twin->start, d->start, sizeof d->start) && twin->bbt == d->bbt);
        if (!full)
            continue;
        snprintf(cmd, sizeof cmd,
                 "./mkfs.filsys -v sysvr2 -a 68k -B 1024 -S %d %s >/dev/null 2>&1 && "
                 "./fsck.filsys -n %s 2>&1; echo rc=$?", last, img, img);
        tool_out(cmd, out, sizeof out);
        snprintf(what, sizeof what, "iv %s: mkfs -S %d, fsck with no options clean", d->desc, last);
        ok(what, strstr(out, "errors=0") && strstr(out, "rc=0"));
    }
    unlink(img);

    /* a Winchester is not a floppy */
    snprintf(cmd, sizeof cmd, "./disklabel.filsys -t unixpc -g 32/4/17 -s 1:8t %s 2>&1", img);
    unlink(img);
    int fdi = open(img, O_RDWR | O_CREAT | O_TRUNC, 0666);
    if (fdi >= 0) {
        if (ftruncate(fdi, 32L * 4 * 17 * 512) != 0) { close(fdi); fdi = -1; }
        else close(fdi);
    }
    tool_out(cmd, out, sizeof out);
    fdi = open(img, O_RDONLY);
    filsys_label_t lab;
    const char *why = NULL;
    uint8_t vhb[16];
    ok("a 17-sector Winchester label is not a floppy, not named Floppy, and has iv's "
       "empty bad-block table at block 1",
       fdi >= 0 && filsys_label_read(fdi, NULL, &lab, &why) == 0 && !lab.floppy &&
       pread(fdi, vhb, sizeof vhb, 0) == (ssize_t)sizeof vhb && memcmp(vhb + 8, "Floppy", 6) &&
       bo_get32be(vhb) == UNIXPC_MAGIC);
    uint8_t h[1024], b[8];
    ok("  ... the table: one block at block 1, checksum word -1, no cells",
       fdi >= 0 && pread(fdi, h, sizeof h, 0) == (ssize_t)sizeof h &&
       pread(fdi, b, sizeof b, 1024) == (ssize_t)sizeof b &&
       bo_get32be(h + 96) == 1 && bo_get16be(h + 100) == 1 &&
       bo_get32be(b) == 0xffffffffu && bo_get32be(b + 4) == 0);
    if (fdi >= 0)
        close(fdi);
    unlink(img);
    boot_code_tests();
}

/* disklabel.filsys, mkfs -S, fsck with no options, a file written and read
 * back through the slice, and the label intact after it all: one kind of
 * label end to end. */
static void label_e2e(const char *what, const char *img, uint64_t bytes,
                      const char *label_args, const char *mkfs_args,
                      int edition, int slice) {
    char cmd[512], out[4096], name[160], want[32];
    unlink(img);
    int fd = open(img, O_RDWR | O_CREAT | O_TRUNC, 0666);
    int made = fd >= 0 && ftruncate(fd, (off_t)bytes) == 0;
    if (fd >= 0)
        close(fd);
    snprintf(cmd, sizeof cmd, "./disklabel.filsys %s %s 2>&1; echo rc=$?", label_args, img);
    tool_out(cmd, out, sizeof out);
    snprintf(name, sizeof name, "%s: disklabel.filsys writes the label", what);
    ok(name, made && strstr(out, "rc=0") != NULL);

    snprintf(cmd, sizeof cmd, "./mkfs.filsys %s -S %d %s 2>&1; echo rc=$?", mkfs_args, slice, img);
    tool_out(cmd, out, sizeof out);
    snprintf(name, sizeof name, "%s: mkfs -S %d", what, slice);
    ok(name, strstr(out, "rc=0") != NULL);

    snprintf(cmd, sizeof cmd, "./fsck.filsys -n %s 2>&1", img);
    tool_out(cmd, out, sizeof out);
    snprintf(want, sizeof want, "(slice %d)", slice);
    snprintf(name, sizeof name, "%s: fsck with no options finds slice %d, clean", what, slice);
    ok(name, strstr(out, want) && strstr(out, "errors=0"));

    filsys_t *fs = NULL;
    const char *err = NULL;
    int wrote = 0;
    static const char text[] = "through the label\n";
    if (filsys_open_disk(&fs, edition, img, 0, 0, 0, 0, NULL, NULL, 0, NULL,
                         1, &err, slice, NULL) == 0) {
        uint32_t ino = 0;
        wrote = filsys_create(fs, "/f", 0644, 0, 0, &ino) == 0 &&
                filsys_write(fs, "/f", text, sizeof text - 1, 0) == (ssize_t)(sizeof text - 1);
        filsys_close(fs);
    }
    char back[64] = "";
    fs = NULL;
    if (filsys_open_disk(&fs, edition, img, 1, 0, 0, 0, NULL, NULL, 0, NULL,
                         1, &err, slice, NULL) == 0) {
        (void)filsys_read(fs, "/f", back, sizeof back - 1, 0);
        filsys_close(fs);
    }
    snprintf(name, sizeof name, "%s: a file written in slice %d reads back", what, slice);
    ok(name, wrote && !strcmp(back, text));

    snprintf(cmd, sizeof cmd, "./disklabel.filsys %s 2>&1; ./fsck.filsys -n %s 2>&1", img, img);
    tool_out(cmd, out, sizeof out);
    snprintf(name, sizeof name, "%s: the label and the filesystem survive", what);
    ok(name, strstr(out, "disk label") && strstr(out, "errors=0"));
    unlink(img);
}

/* Writes through a slice never land on its label's sectors. */
static void label_protect_test(void) {
    const char *img = "test_matrix_bsdlabel.img";
    int fd = open(img, O_RDWR | O_CREAT | O_TRUNC, 0666);
    filsys_label_t spec;
    memset(&spec, 0, sizeof spec);
    spec.mask = 3;
    spec.start[0] = 0;  spec.size[0] = 100;
    spec.start[1] = 100;
    const char *why = NULL;
    int rc = fd >= 0 && ftruncate(fd, 200 * 512) == 0
             ? filsys_label_write(fd, "bsd211", &spec, &why) : -1;
    ok("bsd211 label written by the library", rc == 0);
    filsys_label_t rd;
    ok("bsd211 label reads back: a 0..100, b 100..200",
       rc == 0 && filsys_label_read(fd, NULL, &rd, &why) == 0 && !strcmp(rd.kind, "bsd211") &&
       rd.mask == 3 && rd.size[0] == 100 && rd.start[1] == 100 && rd.size[1] == 100);
    filsys_edition_t ed;
    memset(&ed, 0, sizeof ed);
    ed.fd = fd;
    ed.io = &filsys_io_file;
    uint8_t z[512] = {0};
    int bound = fd >= 0 && filsys_label_bind(&ed, 0, &why) == 0;
    ok("a write over the label sector is refused",
       bound && ed.io->write(&ed, z, 512, 512) == -EROFS);
    ok("a write beside it lands", bound && ed.io->write(&ed, z, 512, 1024) == 0);
    ok("a write past the slice is refused", bound && ed.io->write(&ed, z, 512, 100 * 512) != 0);
    filsys_io_release(&ed);
    ok("the label survives", filsys_label_read(fd, NULL, &rd, &why) == 0);

    spec.start[1] = 150;  spec.size[1] = 100;
    ok("a slice past the disk is refused before writing",
       filsys_label_write(fd, "mbr", &spec, &why) != 0);
    if (fd >= 0)
        close(fd);
    unlink(img);
}

/* A flat image whose block 0 is a PC boot sector (0xAA55, an entry that
 * looks sane) is still read flat when no slice holds a filesystem. */
static void label_flat_fallback_test(void) {
    const char *img = "test_matrix_bootsec.img";
    char cmd[256], out[2048];
    unlink(img);
    snprintf(cmd, sizeof cmd, "./mkfs.filsys -v v7 %s 2000 >/dev/null 2>&1", img);
    tool_out(cmd, out, sizeof out);
    int fd = open(img, O_RDWR);
    uint8_t sec[512] = {0};
    sec[446 + 4] = 0x0b;                 /* a FAT32 entry: 10..19 */
    sec[446 + 8] = 10;
    sec[446 + 12] = 10;
    sec[510] = 0x55;
    sec[511] = 0xaa;
    int put = fd >= 0 && pwrite(fd, sec, 512, 0) == 512;
    if (fd >= 0)
        close(fd);
    snprintf(cmd, sizeof cmd, "./fsck.filsys -n %s 2>&1", img);
    tool_out(cmd, out, sizeof out);
    ok("a boot sector that looks like an MBR: the flat filesystem is still found",
       put && strstr(out, "errors=0") && !strstr(out, "slice"));
    unlink(img);
}

/* mkfs -l and -c: bad blocks go into inode 1, never onto the free list. */
static uint32_t scan_bad_a, scan_bad_b, scan_bsize;
static int scan_read(filsys_edition_t *fs, void *buf, size_t n, off_t off) {
    uint64_t first = (uint64_t)off / scan_bsize, last = ((uint64_t)off + n - 1) / scan_bsize;
    if ((first <= scan_bad_a && scan_bad_a <= last) || (first <= scan_bad_b && scan_bad_b <= last))
        return -EIO;
    return filsys_io_file.read(fs, buf, n, off);
}
static const filsys_io_t scan_io = { scan_read, NULL, NULL, NULL };

/* V7 and 32V: the free list is rebuilt in the order of their icheck -s
 * (icheck.c, makefree), as a native repair of the Bostic V7 and 32V disks
 * showed; mkfs writes their s_m/s_n defaults (3, 500); the totals are right
 * (icheck's s_tfree is one too high and its s_tinode 0); and the last block,
 * which icheck never frees when fsize-1 is a multiple of s_n, is free. */
static uint32_t ick_get32(const uint8_t *b, int pdp) {
    return pdp ? ((uint32_t)b[1] << 24 | (uint32_t)b[0] << 16 | (uint32_t)b[3] << 8 | b[2])
               : ((uint32_t)b[3] << 24 | (uint32_t)b[2] << 16 | (uint32_t)b[1] << 8 | b[0]);
}
static int ick_check(const char *ed, int pdp, const char *mopt, uint32_t fsize) {
    const char *img = "test_matrix_icheck.img";
    char cmd[512], out[4096];
    unlink(img);
    snprintf(cmd, sizeof cmd, "./mkfs.filsys -v %s %s %s %u >/dev/null 2>&1; "
             "./fsck.filsys -v %s -s -y %s >/dev/null 2>&1; ./fsck.filsys -n -v %s %s 2>&1",
             ed, mopt, img, fsize, ed, img, ed, img);
    tool_out(cmd, out, sizeof out);
    if (!strstr(out, "errors=0") || !strstr(out, "missing=0"))
        return 0;
    FILE *f = fopen(img, "rb");
    if (!f)
        return 0;
    static uint8_t d[2000 * 512];
    size_t got = fread(d, 1, sizeof d, f);
    fclose(f);
    if (got < (size_t)fsize * 512)
        return 0;
    /* the superblock: PDP-11 V7 packing, or 32V's 4-byte alignment */
    const uint8_t *sb = d + 512;
    int fs_o = pdp ? 2 : 4, nf_o = pdp ? 6 : 8, fr_o = pdp ? 8 : 12, tm_o = pdp ? 414 : 420;
    uint32_t isize = sb[0] | sb[1] << 8;
    int m = sb[tm_o + 10] | sb[tm_o + 11] << 8, n = sb[tm_o + 12] | sb[tm_o + 13] << 8;
    uint32_t tfree = ick_get32(sb + tm_o + 4, pdp);
    uint32_t tinode = sb[tm_o + 8] | sb[tm_o + 9] << 8;
    if (ick_get32(sb + fs_o, pdp) != fsize)
        return 0;
    /* the free blocks in the order alloc() takes them */
    static uint32_t walk[2000];
    uint32_t nwalk = 0;
    int nfree = (int16_t)(sb[nf_o] | sb[nf_o + 1] << 8);
    uint32_t cache[50];
    for (int i = 0; i < nfree && i < 50; i++)
        cache[i] = ick_get32(sb + fr_o + 4 * i, pdp);
    while (nfree > 0 && nwalk < 2000) {
        uint32_t b = cache[--nfree];
        if (b == 0)
            break;
        walk[nwalk++] = b;
        if (nfree == 0) {
            const uint8_t *c = d + (size_t)b * 512;
            nfree = pdp ? (int16_t)(c[0] | c[1] << 8) : (int)ick_get32(c, 0);
            for (int i = 0; i < nfree && i < 50; i++)
                cache[i] = ick_get32(c + (pdp ? 2 : 4) + 4 * i, pdp);
        }
    }
    /* icheck's order over the same blocks: alloc() takes them in reverse */
    static uint8_t isfree[2000];
    memset(isfree, 0, sizeof isfree);
    for (uint32_t i = 0; i < nwalk; i++)
        isfree[walk[i]] = 1;
    int nn = n, mm = m;
    char flg[500] = {0};
    int adr[500];
    for (int j = 0, i = 0; j < nn; j++) {
        while (flg[i])
            i = (i + 1) % nn;
        adr[j] = i + 1;
        flg[i] = 1;
        i = (i + mm) % nn;
    }
    static uint32_t order[2000];
    uint32_t norder = 0;
    uint32_t dd = fsize - 1;
    while (dd % (uint32_t)nn)
        dd++;
    if (dd == fsize - 1 && isfree[dd])
        order[norder++] = dd;
    for (; dd > 0; dd -= (uint32_t)nn)
        for (int i = 0; i < nn; i++) {
            if (dd < (uint32_t)adr[i])
                continue;
            uint32_t b = dd - (uint32_t)adr[i];
            if (b >= isize && b < fsize && isfree[b])
                order[norder++] = b;
        }
    if (norder != nwalk)
        return 0;
    for (uint32_t i = 0; i < nwalk; i++)
        if (walk[i] != order[norder - 1 - i])
            return 0;
    uint32_t maxino = (isize - 2) * 8, used = 0;
    for (uint32_t ino = 1; ino <= maxino; ino++) {
        const uint8_t *ip = d + 1024 + (size_t)(ino - 1) * 64;
        if (ip[0] | ip[1])
            used++;
    }
    unlink(img);
    return tfree == nwalk && tinode == maxino - used &&
           (strcmp(mopt, "") ? (m == 1 && n == 1) : (m == 3 && n == 500)) &&
           isfree[fsize - 1];
}

static void icheck_order_tests(void) {
    ok("v7: mkfs writes s_m 3, s_n 500; -s lays the free list in icheck's order, totals right",
       ick_check("v7", 1, "", 2000));
    ok("32v: the same, and its s_tfree/s_tinode are written",
       ick_check("32v", 0, "", 2000));
    ok("v7 with s_n 1: the last block, which icheck never frees, is free",
       ick_check("v7", 1, "-m 1 -n 1", 2000));
    ok("v7 with fsize-1 a multiple of 500: the last block is free",
       ick_check("v7", 1, "", 1501));
}

/* F2-F4 and F8-F9 of docs/comparison.md. */
static int patch_dir_entry(const char *img, filsys_t *fs, const char *dir,
                           const char *from, const char *to) {
    /* Find the 16-byte entry named `from` in `dir`'s first block and rename it
     * in place to `to`, or (to == NULL) clear its inode number: the damage the
     * library itself now refuses to make. */
    uint32_t dino;
    filsys_inode_t dip;
    if (filsys_lookup(fs, dir, &dino, &dip))
        return -1;
    uint64_t pa = 0, pl = 0;
    int type = 0;
    if (filsys_bmap_ino(fs, dino, 0, 512, &pa, &pl, &type) || !pa)
        return -1;
    int fd = open(img, O_RDWR);
    if (fd < 0)
        return -1;
    uint8_t b[512];
    int done = -1;
    if (pread(fd, b, 512, (off_t)pa) == 512) {
        for (int i = 0; i < 512; i += 16)
            if ((b[i] | b[i + 1]) && !strncmp((char *)b + i + 2, from, 14)) {
                if (to) {
                    memset(b + i + 2, 0, 14);
                    memcpy(b + i + 2, to, strlen(to));
                } else {
                    b[i] = b[i + 1] = 0;
                }
                done = pwrite(fd, b, 512, (off_t)pa) == 512 ? 0 : -1;
                break;
            }
    }
    close(fd);
    return done;
}

/* Linked directories (V7 lets the superuser link a directory, and filsys
 * keeps that; README "Hard-linking a directory").  Such a directory has several
 * names but one "..", and only the parent ".." names counts it.  rename moved
 * ".." to the new parent whatever it named, and lowered the old parent, so a
 * name moved out of a parent ".." did not name left one count high and one low
 * (fsck: "too low: unsafe"); rename over an empty directory that had another
 * name freed it under that name; rmdir of the last name lowered the parent that
 * name was in.  Each case is a script the comparison property test found,
 * shrunk to its last operation, run on every directory format. */
static void linked_dir_tests(void) {
    static const char *const cases[] = {
        "m/d1 m/d2 m/d2/d2 l/d2/d2,/d1/d1 r/d1/d1,/a",
        "m/d1 m/d2 m/d2/d1 r/d2,/d1/e m/d1/e/b l/d1/e/d1,/d1/e/e r/d1/e/b,/d1/e/e",
        "m/d1 m/d2 l/d1,/d2/a r/d2/a,/a",
        "m/d1 m/d2 m/d1/d1 l/d1/d1,/d2/d2 l/d2/d2,/dd r/dd,/d1/c",
        "m/d1 m/d2 m/d1/e m/b r/d1/e,/d2/c l/b,/d1/b r/d2/c,/d1/b",
        "m/d1 m/d2 l/d1,/d2/c r/d2/c,/d2/dd",
        "m/a m/b m/a/x l/a/x,/b/y d/a/x d/b/y",
    };
    const char *eds[] = { "v6", "v7", "bsd29", "bsd211", "sysvr2", "sysvr4", "xenix" };
    const char *img = "test_matrix_ldir.img";
    char cmd[512], out[4096], what[160];
    for (size_t e = 0; e < sizeof eds / sizeof eds[0]; e++) {
        for (size_t c = 0; c < sizeof cases / sizeof cases[0]; c++) {
            filsys_t *fs = NULL;
            unlink(img);
            snprintf(cmd, sizeof cmd, "./mkfs.filsys -v %s %s 4000 >/dev/null 2>&1", eds[e], img);
            tool_out(cmd, out, sizeof out);
            int rcs = 0;
            if (filsys_open(&fs, filsys_edition_by_name(eds[e]), img, 0, 0, 0, 0, NULL) != 0) {
                rcs = -1;
            } else {
                char buf[256];
                snprintf(buf, sizeof buf, "%s", cases[c]);
                char *save = NULL;
                for (char *op = strtok_r(buf, " ", &save); op && rcs == 0; op = strtok_r(NULL, " ", &save)) {
                    char *b = strchr(op + 1, ',');
                    if (b) *b++ = 0;
                    switch (op[0]) {
                    case 'm': rcs = filsys_mkdir(fs, op + 1, 0755, 0, 0); break;
                    case 'l': rcs = filsys_link(fs, op + 1, b); break;
                    case 'r': rcs = filsys_rename(fs, op + 1, b, 0, 0); break;
                    case 'd': rcs = filsys_rmdir(fs, op + 1); break;
                    }
                }
                /* the replaced name's other name (case 5: /b) still a directory */
                if (rcs == 0 && c == 4) {
                    uint32_t ino;
                    filsys_stat_t sb;
                    rcs = filsys_lookup(fs, "/b", &ino, NULL) == 0 &&
                          filsys_stat_ino(fs, ino, &sb) == 0 && S_ISDIR(sb.mode) ? 0 : -1;
                }
                filsys_close(fs);
            }
            snprintf(what, sizeof what, "%s: linked directory case %zu runs and fsck is clean",
                     eds[e], c + 1);
            ok(what, rcs == 0 && fsck_is_clean(eds[e], img));
        }
    }
    unlink(img);
}

/* System V's free list (SVR2 and SVR4): mkfs and fsck -s lay it out as the
 * UNIX PC 3.51 mkfs.c and fsck.c do, AT&T's SVR2 code: s_dinfo[0] and [1] are
 * the gap and cylinder in 512-byte sectors (7 and 400 by default, and when
 * fsck finds them invalid); each cylinder is freed every gap-th block, from the
 * end of the disk down, so allocation runs up from the i-list; and mkfs makes
 * one inode for every four blocks. */
static void sysv_freelist_tests(void) {
    const char *a = "test_matrix_svfl_a.img", *b = "test_matrix_svfl_b.img";
    char cmd[512], out[4096];
    uint8_t sa[512], sb[512];
    static uint8_t ia[6000 * 1024], ib[6000 * 1024];
    unlink(a);
    snprintf(cmd, sizeof cmd, "./mkfs.filsys -v sysvr2 -B 1024 %s 6000 >/dev/null 2>&1", a);
    tool_out(cmd, out, sizeof out);
    int fa = open(a, O_RDONLY);
    int got = fa >= 0 && pread(fa, sa, 512, 512) == 512;
    ok("sysvr2 mkfs: s_dinfo 7 and 400, one inode for every four blocks",
       got && bo_get16le(sa + 424) == 7 && bo_get16le(sa + 426) == 400 &&
       bo_get16le(sa + 0) == 6000 / 64 + 2);
    filsys_t *fs = NULL;
    uint32_t first = 0;
    if (filsys_open(&fs, FILSYS_SVR2, a, 0, 0, 0, 0, NULL) == 0) {
        uint32_t ino;
        filsys_inode_t ip;
        if (filsys_create(fs, "/f", S_IFREG | 0644, 0, 0, &ino) == 0 &&
            filsys_write(fs, "/f", "x", 1, 0) == 1 && filsys_read_inode(fs, ino, &ip) == 0)
            first = ip.addr[0];
        filsys_close(fs);
    }
    /* the root took isize (95); then every third 1K block (gap 7 sectors) */
    ok("sysvr2: allocation runs up the disk from the i-list, at the gap", first == 98);
    if (fa >= 0)
        close(fa);

    /* fsck -s lays down the list mkfs laid: the image comes back the same but
     * for s_time (at 420) and what follows it in the superblock */
    unlink(a);
    tool_out(cmd, out, sizeof out);
    snprintf(cmd, sizeof cmd, "cp %s %s && ./fsck.filsys -s -v sysvr2 %s >/dev/null 2>&1", a, b, b);
    tool_out(cmd, out, sizeof out);
    fa = open(a, O_RDONLY);
    int fb = open(b, O_RDWR);
    got = fa >= 0 && fb >= 0 && pread(fa, ia, sizeof ia, 0) == (ssize_t)sizeof ia &&
          pread(fb, ib, sizeof ib, 0) == (ssize_t)sizeof ib;
    /* the cache's slots past s_nfree (at 8) hold whatever was there: mkfs's
     * last one is the block the root took; they are not part of the list */
    if (got)
        for (uint32_t k = bo_get16le(ia + 512 + 8); k < 50; k++) {
            memset(ia + 512 + 12 + 4 * k, 0, 4);
            memset(ib + 512 + 12 + 4 * k, 0, 4);
        }
    ok("sysvr2 fsck -s rebuilds exactly the free list mkfs laid down",
       got && memcmp(ia, ib, 512 + 420) == 0 && memcmp(ia + 1024, ib + 1024, sizeof ia - 1024) == 0);

    /* s_dinfo zeroed: fsck -s says so and uses 7 and 400, as the 3B1's does */
    memset(sb, 0, 8);
    int z = fb >= 0 && pwrite(fb, sb, 4, 512 + 424) == 4;
    if (fb >= 0)
        close(fb);
    snprintf(cmd, sizeof cmd, "./fsck.filsys -s -v sysvr2 %s >/dev/null 2>&1", b);
    tool_out(cmd, out, sizeof out);
    fb = open(b, O_RDONLY);
    got = z && fb >= 0 && pread(fb, sb, 512, 512) == 512 && pread(fb, ib, sizeof ib, 0) == (ssize_t)sizeof ib;
    ok("sysvr2 fsck -s: an invalid s_dinfo becomes 7 and 400, the same list",
       got && bo_get16le(sb + 424) == 7 && bo_get16le(sb + 426) == 400 &&
       memcmp(ia + 1024, ib + 1024, sizeof ia - 1024) == 0);
    if (fa >= 0)
        close(fa);
    if (fb >= 0)
        close(fb);
    unlink(a);
    unlink(b);
}

static void comparison_fix_tests(void) {
    char cmd[512], out[4096];
    const char *img = "test_matrix_cmp.img";
    filsys_t *fs = NULL;
    const char *err = NULL;

    /* F2: V7's kernel never keeps s_tfree/s_tinode, so statfs counts. */
    unlink(img);
    snprintf(cmd, sizeof cmd, "./mkfs.filsys -v v7 %s 4000 >/dev/null 2>&1", img);
    tool_out(cmd, out, sizeof out);
    int wrote = 0;
    int fd = open(img, O_RDWR);
    if (fd >= 0) {   /* s_tfree at 418 (middle-endian), s_tinode at 422 */
        uint8_t w[6] = { 0, 0, 0x34, 0x12, 0x99, 0x09 };
        wrote = pwrite(fd, w, sizeof w, 512 + 418) == (ssize_t)sizeof w;
        close(fd);
    }
    filsys_statfs_t st;
    memset(&st, 0, sizeof st);
    int sok = filsys_open_arch(&fs, FILSYS_V7, img, 0, 0, 0, 0, NULL, NULL, 0, NULL, 1, &err) == 0 &&
              filsys_statfs(fs, &st) == 0;
    if (fs) { filsys_close(fs); fs = NULL; }
    snprintf(cmd, sizeof cmd, "./fsck.filsys -n -v v7 %s 2>&1", img);
    tool_out(cmd, out, sizeof out);
    char want[64];
    snprintf(want, sizeof want, "free blocks=%llu ", (unsigned long long)st.bfree);
    ok("v7 statfs counts free blocks instead of trusting a stale s_tfree",
       wrote && sok && st.bfree != 0x1234 && strstr(out, want) != NULL);

    /* F8: s_tinode stays right when inodes are freed into a full cache. */
    {
        int tok = 1;
        const char *eds[] = { "sysvr2", "sysvr4" };
        for (int e = 0; e < 2; e++) {
            unlink(img);
            snprintf(cmd, sizeof cmd, "./mkfs.filsys -v %s %s 8000 >/dev/null 2>&1", eds[e], img);
            tool_out(cmd, out, sizeof out);
            if (filsys_open(&fs, filsys_edition_by_name(eds[e]), img, 0, 0, 0, 0, NULL) != 0) {
                tok = 0;
                continue;
            }
            char nm[32];
            for (int i = 0; i < 160; i++) {
                snprintf(nm, sizeof nm, "/f%d", i);
                filsys_create(fs, nm, 0644, 0, 0, NULL);
            }
            for (int i = 0; i < 160; i++) {
                snprintf(nm, sizeof nm, "/f%d", i);
                filsys_unlink(fs, nm, 0);
            }
            filsys_close(fs);
            fs = NULL;
            snprintf(cmd, sizeof cmd, "./fsck.filsys -n -v %s %s 2>&1", eds[e], img);
            tool_out(cmd, out, sizeof out);
            if (!strstr(out, "errors=0"))
                tok = 0;
        }
        ok("s_tinode counts inodes freed into a full cache (sysvr2, sysvr4)", tok);
    }
    /* ... and preen corrects a wrong total, as System V fsck does */
    {
        unlink(img);
        snprintf(cmd, sizeof cmd, "./mkfs.filsys -v sysvr2 %s 8000 >/dev/null 2>&1", img);
        tool_out(cmd, out, sizeof out);
        int pfd = open(img, O_RDWR);
        int pw = 0;
        if (pfd >= 0) {   /* s_tinode at 436 (little-endian sysvr2) */
            uint8_t w[2] = { 0x10, 0 };
            pw = pwrite(pfd, w, 2, 512 + 436) == 2;
            close(pfd);
        }
        snprintf(cmd, sizeof cmd, "./fsck.filsys -p -f -v sysvr2 %s 2>&1", img);
        tool_out(cmd, out, sizeof out);
        int said = strstr(out, "superblock totals corrected") != NULL;
        snprintf(cmd, sizeof cmd, "./fsck.filsys -n -v sysvr2 %s 2>&1", img);
        tool_out(cmd, out, sizeof out);
        ok("fsck -p corrects a wrong s_tinode", pw && said && strstr(out, "errors=0"));
    }

    /* F9: named pipes where the edition has the type, EPERM where it has not */
    {
        const char *eds[] = { "sysiii", "sysvr2", "sysvr4", "xenix", "coherent", "v7" };
        int fok = 1;
        for (int e = 0; e < 6; e++) {
            unlink(img);
            snprintf(cmd, sizeof cmd, "./mkfs.filsys -v %s %s 4000 >/dev/null 2>&1", eds[e], img);
            tool_out(cmd, out, sizeof out);
            if (filsys_open(&fs, filsys_edition_by_name(eds[e]), img, 0, 0, 0, 0, NULL) != 0) {
                fok = 0;
                continue;
            }
            int rc = filsys_mknod(fs, "/p", S_IFIFO | 0644, 0, 0, 0);
            filsys_stat_t sb;
            uint32_t pino = 0;
            memset(&sb, 0, sizeof sb);
            int isv7 = e == 5;
            if (isv7)
                fok &= rc == -EPERM;
            else
                fok &= rc == 0 && filsys_lookup(fs, "/p", &pino, NULL) == 0 &&
                       filsys_stat_ino(fs, pino, &sb) == 0 && S_ISFIFO(sb.mode) &&
                       filsys_unlink(fs, "/p", 0) == 0;
            filsys_close(fs);
            fs = NULL;
            snprintf(cmd, sizeof cmd, "./fsck.filsys -n -v %s %s 2>&1", eds[e], img);
            tool_out(cmd, out, sizeof out);
            fok &= strstr(out, "errors=0") != NULL;
        }
        ok("mkfifo on System III/V, Xenix and Coherent; EPERM on V7", fok);
    }

    /* F4: path calls refuse what would corrupt the volume. */
    unlink(img);
    snprintf(cmd, sizeof cmd, "./mkfs.filsys -v v7 %s 4000 >/dev/null 2>&1", img);
    tool_out(cmd, out, sizeof out);
    if (filsys_open_arch(&fs, FILSYS_V7, img, 0, 0, 0, 0, NULL, NULL, 0, NULL, 1, &err) == 0) {
        filsys_create(fs, "/a", 0644, 0, 0, NULL);
        filsys_create(fs, "/b", 0644, 0, 0, NULL);
        filsys_create(fs, "/f", 0644, 0, 0, NULL);
        filsys_mkdir(fs, "/d", 0755, 0, 0);
        ok("link onto an existing name is EEXIST", filsys_link(fs, "/a", "/b") == -EEXIST);
        ok("rename into a regular file is ENOTDIR", filsys_rename(fs, "/a", "/f/x", 0, 0) == -ENOTDIR);
        ok("rmdir of d/. is EINVAL", filsys_rmdir(fs, "/d/.") == -EINVAL);
        ok("rename of d/. is EINVAL", filsys_rename(fs, "/d/.", "/e", 0, 0) == -EINVAL);
        ok("truncate of a directory is EISDIR", filsys_truncate(fs, "/d", 0) == -EISDIR);
        ok("write into a directory is EISDIR", filsys_write(fs, "/d", "x", 1, 0) == -EISDIR);
        ok("unlink of a directory is EISDIR", filsys_unlink(fs, "/d", 0) == -EISDIR);
        ok("rename of a missing name to itself is ENOENT", filsys_rename(fs, "/nx", "/nx", 0, 0) == -ENOENT);
        ok("rename of a name to itself is a no-op", filsys_rename(fs, "/a", "/a", 0, 0) == 0);
        /* the refusals above must not stop rename moving a directory, which
         * drops the old name of a directory as unlink may not */
        filsys_mkdir(fs, "/d/sub", 0755, 0, 0);
        /* OB-18: 2.11BSD's rename leaves the parent one link high when it
         * replaces a directory, and its rmdir then refuses the emptied
         * parent; here the parent ends right and empties */
        filsys_mkdir(fs, "/q", 0755, 0, 0);
        filsys_mkdir(fs, "/q/x", 0755, 0, 0);
        filsys_mkdir(fs, "/q/y", 0755, 0, 0);
        ok("a directory renamed over an empty one leaves the parent's count right",
           filsys_rename(fs, "/q/x", "/q/y", 0, 0) == 0 &&
           filsys_rmdir(fs, "/q/y") == 0 && filsys_rmdir(fs, "/q") == 0);
        ok("a directory still renames, across parents too",
           filsys_rename(fs, "/d", "/e", 0, 0) == 0 &&
           filsys_mkdir(fs, "/p", 0755, 0, 0) == 0 &&
           filsys_rename(fs, "/e/sub", "/p/sub", 0, 0) == 0 &&
           filsys_rmdir(fs, "/p/sub") == 0 && filsys_rmdir(fs, "/p") == 0);
        filsys_close(fs);
        fs = NULL;
    }
    snprintf(cmd, sizeof cmd, "./fsck.filsys -n -v v7 %s 2>&1", img);
    tool_out(cmd, out, sizeof out);
    ok("after the refused calls the volume is clean", strstr(out, "errors=0") != NULL);

    /* F3: two entries of one name in a directory (made by hand: "b" -> "a"). */
    int patched = -1;
    if (filsys_open_arch(&fs, FILSYS_V7, img, 0, 0, 0, 0, NULL, NULL, 0, NULL, 1, &err) == 0) {
        patched = patch_dir_entry(img, fs, "/", "b", "a");
        filsys_close(fs);
        fs = NULL;
    }
    tool_out(cmd, out, sizeof out);
    ok("fsck reports a name that appears twice in a directory",
       patched == 0 && strstr(out, "name \"a\" appears more than once"));

    /* F3: a directory cut off from the root (its entry cleared by hand). */
    unlink(img);
    snprintf(cmd, sizeof cmd, "./mkfs.filsys -v v7 %s 4000 >/dev/null 2>&1", img);
    tool_out(cmd, out, sizeof out);
    patched = -1;
    if (filsys_open_arch(&fs, FILSYS_V7, img, 0, 0, 0, 0, NULL, NULL, 0, NULL, 1, &err) == 0) {
        filsys_mkdir(fs, "/d", 0755, 0, 0);
        filsys_mkdir(fs, "/d/s", 0755, 0, 0);
        patched = patch_dir_entry(img, fs, "/", "d", NULL);
        filsys_close(fs);
        fs = NULL;
    }
    snprintf(cmd, sizeof cmd, "./fsck.filsys -n -v v7 %s 2>&1", img);
    tool_out(cmd, out, sizeof out);
    ok("fsck reports directories not reachable from the root",
       patched == 0 && strstr(out, "is not reachable from the root"));
    unlink(img);
}

/* Three finds from the real images in prebsd (2026-12-03). */
static void real_image_detect_tests(void) {
    char cmd[1024], out[8192];

    /* Coherent ends its free chain with a block whose count is 0 (coh.386/fs2.c
     * bfree); the probe refused that, so no Coherent 4.10 floppy was found.
     * mkfs now writes the same end, the probe accepts it, and the allocator
     * stops there: fill the disk, then fsck. */
    const char *ci = "test_matrix_coh.img";
    unlink(ci);
    snprintf(cmd, sizeof cmd, "./mkfs.filsys -v coherent %s 2880 >/dev/null 2>&1 && ./findfs.filsys %s 2>&1", ci, ci);
    tool_out(cmd, out, sizeof out);
    ok("coherent: findfs finds a filesystem whose chain ends in a 0-count block",
       strstr(out, "Coherent filesystem at block 0") != NULL);
    int chain_end0 = 0;
    int fd = open(ci, O_RDONLY);
    if (fd >= 0) {
        uint8_t b[512];
        if (pread(fd, b, 512, 512) == 512) {
            uint32_t head = (uint32_t)(b[8] | b[9] << 8) << 16 | (uint32_t)(b[10] | b[11] << 8);
            for (int hops = 0; head && hops < 100; hops++) {
                if (pread(fd, b, 512, (off_t)head * 512) != 512)
                    break;
                if ((b[0] | b[1] << 8) == 0) { chain_end0 = 1; break; }
                head = (uint32_t)(b[2] | b[3] << 8) << 16 | (uint32_t)(b[4] | b[5] << 8);
            }
        }
        close(fd);
    }
    ok("coherent: mkfs ends the chain as Coherent's bfree does", chain_end0);
    filsys_t *fs = NULL;
    const char *err = NULL;
    int full = 0;
    if (filsys_open_arch(&fs, FILSYS_COHERENT, ci, 0, 0, 0, 0, NULL, NULL, 0, NULL, 1, &err) == 0) {
        static char big[512 * 32];
        memset(big, 'c', sizeof big);
        uint32_t ino;
        for (int i = 0; i < 400 && !full; i++) {
            char nm[32];
            snprintf(nm, sizeof nm, "/f%d", i);
            if (filsys_create(fs, nm, 0644, 0, 0, &ino) != 0) { full = 1; break; }
            if (filsys_write(fs, nm, big, sizeof big, 0) != (ssize_t)sizeof big) full = 1;
        }
        filsys_close(fs);
    }
    snprintf(cmd, sizeof cmd, "./fsck.filsys -n %s 2>&1", ci);
    tool_out(cmd, out, sizeof out);
    ok("coherent: filled to ENOSPC through the 0-count end, fsck clean",
       full && strstr(out, "errors=0") && strstr(out, "dup=0"));
    unlink(ci);

    /* findfs jumped to the end of a filesystem it found and then stepped one
     * block further, so a filesystem starting right there (System V R2's /usr
     * after its root) was never probed. */
    const char *a = "test_matrix_adj.img", *b2 = "test_matrix_adj2.img";
    unlink(a); unlink(b2);
    snprintf(cmd, sizeof cmd,
             "./mkfs.filsys -v v7 %s 1000 >/dev/null 2>&1 && ./mkfs.filsys -v v7 %s 1000 >/dev/null 2>&1",
             a, b2);
    tool_out(cmd, out, sizeof out);
    int joined = append_file(b2, a) == 0;
    snprintf(cmd, sizeof cmd, "./findfs.filsys %s 2>&1", a);
    tool_out(cmd, out, sizeof out);
    ok("findfs finds a filesystem that starts where the one before it ends",
       joined && strstr(out, "at block 0 ") && strstr(out, "at block 1000 "));
    unlink(a); unlink(b2);

    /* It kept 256 candidates and dropped the rest without a word. */
    unlink(a); unlink(b2);
    snprintf(cmd, sizeof cmd, "./mkfs.filsys -v v7 %s 100 >/dev/null 2>&1", a);
    tool_out(cmd, out, sizeof out);
    int appended = 0;
    while (appended < 300 && append_file(a, b2) == 0)
        appended++;
    snprintf(cmd, sizeof cmd, "./findfs.filsys %s 2>&1", b2);
    int count = 0;
    for (const char *p = tool_says(cmd); p; p = strchr(p, '\n'), p = p ? p + 1 : NULL)
        count += !strncmp(p, "found a ", 8);
    ok("findfs reports more than 256 filesystems", appended == 300 && count == 300);
    unlink(a); unlink(b2);

    /* simh grows a disk file only as far as the guest wrote: a filesystem may
     * run a few blocks past the end of its file.  Those read as zeros; a
     * superblock claiming much more than the file is still refused. */
    const char *s = "test_matrix_short.img";
    unlink(s);
    snprintf(cmd, sizeof cmd,
             "./mkfs.filsys -v v7 %s 2000 >/dev/null 2>&1", s);
    tool_out(cmd, out, sizeof out);
    int cut = set_size(s, 1999 * 512) == 0;
    snprintf(cmd, sizeof cmd, "./fsck.filsys -n %s 2>&1", s);
    tool_out(cmd, out, sizeof out);
    ok("a file one block short of its filesystem opens", cut && strstr(out, "used blocks=") != NULL);
    cut = set_size(s, 1000 * 512) == 0;
    snprintf(cmd, sizeof cmd, "./fsck.filsys -n -v v7 %s 2>&1", s);
    tool_out(cmd, out, sizeof out);
    ok("a file half the size of its filesystem is refused", cut && strstr(out, "used blocks=") == NULL);
    unlink(s);
}

static void mkfs_badblock_tests(void) {
    const char *img = "test_matrix_bad.img", *lst = "test_matrix_bad.lst";
    char cmd[512], out[4096];
    FILE *f = fopen(lst, "w");
    if (f) {
        fputs("# from badblocks\n300\n301\n302\n\n400   # a comment\n300\n", f);
        fclose(f);
    }
    unlink(img);
    snprintf(cmd, sizeof cmd, "./mkfs.filsys -v v7 -l %s %s 2000 2>&1; ./fsck.filsys -n -v v7 %s 2>&1", lst, img, img);
    tool_out(cmd, out, sizeof out);
    ok("mkfs -l: the list is read and the filesystem is clean", strstr(out, "errors=0") && strstr(out, "dup=0"));

    filsys_t *fs = NULL;
    const char *err = NULL;
    filsys_stat_t st;
    memset(&st, 0, sizeof st);
    int filled = 0;
    if (filsys_open_arch(&fs, FILSYS_V7, img, 0, 0, 0, 0, NULL, NULL, 0, NULL, 1, &err) == 0) {
        filsys_stat_ino(fs, 1, &st);
        /* fill the disk: no data may land on a bad block (fsck below would see
         * the block owned twice) */
        static char big[512 * 64];
        memset(big, 'x', sizeof big);
        uint32_t ino;
        for (int i = 0; i < 200; i++) {
            char nm[32];
            snprintf(nm, sizeof nm, "/fill%d", i);
            if (filsys_create(fs, nm, 0644, 0, 0, &ino) != 0)
                break;
            if (filsys_write(fs, nm, big, sizeof big, 0) != (ssize_t)sizeof big)
                break;
            filled++;
        }
        filsys_close(fs);
    }
    ok("mkfs -l: inode 1 holds the 4 distinct blocks", st.size == 4 * 512);
    snprintf(cmd, sizeof cmd, "./fsck.filsys -n -v v7 %s 2>&1", img);
    tool_out(cmd, out, sizeof out);
    ok("mkfs -l: a full disk never reuses a bad block", filled > 0 && strstr(out, "dup=0") && strstr(out, "errors=0"));

    f = fopen(lst, "w");
    if (f) { fputs("5\n", f); fclose(f); }
    snprintf(cmd, sizeof cmd, "./mkfs.filsys -v v7 -l %s %s 2000 2>&1", lst, img);
    tool_out(cmd, out, sizeof out);
    ok("mkfs -l: a bad block in the i-list is refused", strstr(out, "i-list") != NULL);
    f = fopen(lst, "w");
    if (f) { fputs("300\nfoo\n", f); fclose(f); }
    snprintf(cmd, sizeof cmd, "./mkfs.filsys -v v7 -l %s %s 2000 2>&1", lst, img);
    tool_out(cmd, out, sizeof out);
    ok("mkfs -l: a malformed list names its file and line", strstr(out, lst) && strstr(out, ":2"));
    f = fopen(lst, "w");
    if (f) { fputs("300\n", f); fclose(f); }
    snprintf(cmd, sizeof cmd, "./mkfs.filsys -v v6 -l %s %s 2000 2>&1", lst, img);
    tool_out(cmd, out, sizeof out);
    ok("mkfs -l: an edition with no bad-block inode refuses it", strstr(out, "no bad-block inode") != NULL);

    /* -o counts 512-byte blocks whatever the filesystem's own block size */
    snprintf(cmd, sizeof cmd, "./mkfs.filsys -v v8 -o 64 %s 2000 2>&1", img);
    tool_out(cmd, out, sizeof out);
    snprintf(cmd, sizeof cmd, "./fsck.filsys -n -v v8 -o 64 %s 2>&1", img);
    tool_out(cmd, out, sizeof out);
    struct stat ost;
    ok("mkfs, fsck -o: 512-byte blocks on a 1 KB-block filesystem",
       strstr(out, "errors=0") && stat(img, &ost) == 0 && ost.st_size == 64 * 512 + 2000 * 1024);

    /* -c: a scan through a transport that cannot read two blocks */
    int fd = open(img, O_RDWR | O_CREAT | O_TRUNC, 0666);
    filsys_mkfs_opts_t o;
    memset(&o, 0, sizeof o);
    o.blocks = 2000;
    o.scan = 1;
    o.bsize = 0;
    scan_bsize = 1024;
    scan_bad_a = 700;
    scan_bad_b = 1500;
    uint64_t w = 0;
    filsys_io_t io = scan_io;
    io.write = filsys_io_file.write;
    int made = fd >= 0 && ftruncate(fd, 2000 * 1024) == 0 &&
               filsys_mkfs(FILSYS_BSD211, &io, fd, 0, &o, &w, &err) == 0;
    if (fd >= 0)
        close(fd);
    snprintf(cmd, sizeof cmd, "./fsck.filsys -n -v bsd211 %s 2>&1", img);
    tool_out(cmd, out, sizeof out);
    ok("mkfs -c: unreadable blocks found by the scan, filesystem clean",
       made && strstr(out, "errors=0") && strstr(out, "dup=0"));
    fs = NULL;
    memset(&st, 0, sizeof st);
    if (filsys_open_arch(&fs, FILSYS_BSD211, img, 1, 0, 0, 0, NULL, NULL, 0, NULL, 1, &err) == 0) {
        filsys_stat_ino(fs, 1, &st);
        filsys_close(fs);
    }
    ok("mkfs -c: inode 1 holds the two unreadable blocks", st.size == 2 * 1024);
    unlink(img);
    unlink(lst);
}

/* Make an image, create /n, return its inode number (0 on failure). */
static uint32_t make_with_file(const char *ed, int edition, const char *img, const char *extra) {
    char cmd[256], out[1024];
    unlink(img);
    snprintf(cmd, sizeof cmd, "./mkfs.filsys -v %s %s %s 2000 2>&1", ed, extra, img);
    tool_out(cmd, out, sizeof out);
    filsys_t *fs = NULL;
    const char *err = NULL;
    uint32_t ino = 0;
    if (filsys_open_arch(&fs, edition, img, 0, 0, 0, 0, NULL, NULL, 0, NULL, 1, &err) == 0) {
        if (filsys_create(fs, "/n", 0644, 0, 0, &ino))
            ino = 0;
        filsys_close(fs);
    }
    return ino;
}

static void set_mode(const char *img, off_t ilist, uint32_t ino, uint16_t mode) {
    int fd = open(img, O_RDWR);
    uint8_t m[2] = { (uint8_t)mode, (uint8_t)(mode >> 8) };
    if (fd >= 0) {
        if (pwrite(fd, m, 2, ilist + (off_t)(ino - 1) * 64) != 2) {}
        close(fd);
    }
}

/* The clean marks as their kernels keep them, Xenix named files, and the
 * 512-byte Xenix filsys cannot read. */
static void sysv_xenix_state_tests(void) {
    char cmd[256], out[4096];
    const char *img = "test_matrix_state.img";
    uint8_t sb[1024];

    /* SVR4: clean is s_state + s_time == FsOKAY (s5vfsops.c), after mkfs and
     * after a write. */
    uint32_t ino = make_with_file("sysvr4", FILSYS_SVR4, img, "-B 1024");
    int fd = open(img, O_RDONLY);
    int r4 = ino && fd >= 0 && pread(fd, sb, 512, 512) == 512;
    uint32_t st = bo_get32le(sb + 500), tm = bo_get32le(sb + 420);
    if (fd >= 0) close(fd);
    ok("sysvr4: a closed volume has s_state + s_time == FsOKAY",
       r4 && st + tm == 0x7c269d38u && st != 0x7c269d38u);
    snprintf(cmd, sizeof cmd, "./findfs.filsys %s 2>&1", img);
    tool_out(cmd, out, sizeof out);
    ok("sysvr4: the kernel's clean mark is recognised as R4", strstr(out, "sysvr4") != NULL);

    /* Xenix: s_clean 0106 when closed; IFNAM accepted */
    ino = make_with_file("xenix", FILSYS_XENIX, img, "");
    fd = open(img, O_RDONLY);
    int xr = ino && fd >= 0 && pread(fd, sb, 1024, 1024) == 1024;
    if (fd >= 0) close(fd);
    ok("xenix: s_clean is 0106 after a clean close", xr && sb[644] == 0106);
    set_mode(img, 2048, ino, 0050000 | 0644);
    snprintf(cmd, sizeof cmd, "./fsck.filsys -n -v xenix %s 2>&1", img);
    tool_out(cmd, out, sizeof out);
    ok("xenix: a named file (IFNAM) is a known type", strstr(out, "errors=0") && !strstr(out, "unknown type"));
    snprintf(cmd, sizeof cmd, "./fsck.filsys -n -v xenix %s 2>&1", img);
    fd = open(img, O_RDWR);
    uint8_t one[4] = { 1, 0, 0, 0 };
    if (fd >= 0) {
        if (pwrite(fd, one, 4, 1024 + 1020) != 4) {}
        close(fd);
    }
    filsys_t *fs = NULL;
    const char *err = NULL;
    int rc = filsys_open_arch(&fs, FILSYS_XENIX, img, 1, 0, 0, 0, NULL, NULL, 0, NULL, 1, &err);
    if (rc == 0) filsys_close(fs);
    ok("xenix: 512-byte blocks (s_type 1) are refused, not misread", rc != 0);
    snprintf(cmd, sizeof cmd, "./findfs.filsys -V %s 2>&1", img);
    tool_out(cmd, out, sizeof out);
    ok("xenix: findfs says why it cannot read 512-byte Xenix", strstr(out, "512-byte-block Xenix") != NULL);

    /* V7: 050000 is no type of V7's; multiplexed files are */
    ino = make_with_file("v7", FILSYS_V7, img, "");
    set_mode(img, 1024, ino, 0050000 | 0644);
    snprintf(cmd, sizeof cmd, "./fsck.filsys -n -v v7 %s 2>&1", img);
    tool_out(cmd, out, sizeof out);
    ok("v7: mode 050000 is an unknown type", strstr(out, "unknown type") != NULL);
    unlink(img);
}

/* fsck -l and -c: bad blocks added to a live filesystem. */
static uint32_t fsck_bad_blk;
static int fsck_scan_read(filsys_edition_t *fs, void *buf, size_t n, off_t off) {
    uint64_t first = (uint64_t)off / 512, last = ((uint64_t)off + n - 1) / 512;
    if (first <= fsck_bad_blk && fsck_bad_blk <= last)
        return -EIO;
    return filsys_io_file.read(fs, buf, n, off);
}

static void fsck_badblock_tests(void) {
    const char *img = "test_matrix_fbad.img", *lst = "test_matrix_fbad.lst";
    char cmd[512], out[4096];
    unlink(img);
    snprintf(cmd, sizeof cmd, "./mkfs.filsys -v v7 %s 2000 >/dev/null 2>&1", img);
    tool_out(cmd, out, sizeof out);
    /* a file that owns some blocks */
    filsys_t *fs = NULL;
    const char *err = NULL;
    uint32_t fino = 0;
    static char data[512 * 4];
    memset(data, 'd', sizeof data);
    if (filsys_open_arch(&fs, FILSYS_V7, img, 0, 0, 0, 0, NULL, NULL, 0, NULL, 1, &err) == 0) {
        if (filsys_create(fs, "/f", 0644, 0, 0, &fino) == 0)
            (void)filsys_write(fs, "/f", data, sizeof data, 0);
        filsys_close(fs);
    }
    filsys_edition_t e;
    memset(&e, 0, sizeof e);
    e.desc = filsys_getformat(FILSYS_V7);
    filsys_inode_t fip;
    uint32_t owned = 0;
    if (filsys_fl_alloc(&e, &e.desc) == 0 && v7fs_open(&e, img, 1, &e.desc, 0) == 0) {
        if (e.desc.ops->inode->read_inode(&e, fino, &fip) == 0)
            owned = fip.addr[0];
        v7fs_close(&e);
    }
    filsys_fl_free(&e);

    FILE *f = fopen(lst, "w");
    if (f) {
        fprintf(f, "1900\n1901\n%u\n", owned);
        fclose(f);
    }
    snprintf(cmd, sizeof cmd, "./fsck.filsys -n -v v7 -l %s %s 2>&1", lst, img);
    tool_out(cmd, out, sizeof out);
    ok("fsck -n -l: says what it would do, and names the file's inode",
       strstr(out, "1900 would go into") && strstr(out, "belongs to inode"));
    snprintf(cmd, sizeof cmd, "./fsck.filsys -y -v v7 -l %s %s 2>&1; echo rc=$?", lst, img);
    tool_out(cmd, out, sizeof out);
    ok("fsck -y -l: free blocks taken, an owned one refused (exit 1)",
       strstr(out, "1900 goes into") && strstr(out, "1901 goes into") && strstr(out, "rc=1"));
    snprintf(cmd, sizeof cmd, "./fsck.filsys -n -v v7 %s 2>&1", img);
    tool_out(cmd, out, sizeof out);
    ok("fsck -l: the filesystem is clean afterwards", strstr(out, "errors=0") && strstr(out, "dup=0"));
    char back[sizeof data];
    fs = NULL;
    int same = 0;
    if (filsys_open_arch(&fs, FILSYS_V7, img, 1, 0, 0, 0, NULL, NULL, 0, NULL, 1, &err) == 0) {
        same = filsys_read(fs, "/f", back, sizeof back, 0) == (ssize_t)sizeof back &&
               !memcmp(back, data, sizeof data);
        filsys_close(fs);
    }
    ok("fsck -l: the file owning a listed block is untouched", same);

    /* -c: a scan through a transport that cannot read block 1700 */
    memset(&e, 0, sizeof e);
    e.desc = filsys_getformat(FILSYS_V7);
    filsys_check_t rep;
    int rc = -99;
    fsck_bad_blk = 1700;
    filsys_io_t io = { fsck_scan_read, NULL, NULL, NULL };
    if (filsys_fl_alloc(&e, &e.desc) == 0 && v7fs_open(&e, img, 0, &e.desc, 0) == 0) {
        io.write = e.io->write;
        e.io = &io;
        rc = filsys_add_badblocks(&e, NULL, 0, 1, 0, &rep);
        e.io = &filsys_io_file;
        v7fs_close(&e);
    }
    filsys_fl_free(&e);
    ok("fsck -c: the unreadable block is taken", rc == 0 && rep.used_blocks == 1);
    snprintf(cmd, sizeof cmd, "./fsck.filsys -n -v v7 %s 2>&1", img);
    tool_out(cmd, out, sizeof out);
    ok("fsck -c: clean afterwards", strstr(out, "errors=0") && strstr(out, "dup=0"));
    snprintf(cmd, sizeof cmd, "./fsck.filsys -n -v v6 -c %s 2>&1; echo rc=$?", img);
    tool_out(cmd, out, sizeof out);
    ok("fsck -c: V6 (no bad-block inode) refuses", strstr(out, "no bad-block inode") != NULL);
    unlink(img);
    unlink(lst);
}

/* Bad-sector replacement through a slice: the 2.11BSD DEC STD 144 table
 * and the SVR4 alternates table. */
static void put_sector(int fd, uint32_t sec, const char *tag) {
    uint8_t b[512];
    memset(b, 0, sizeof b);
    snprintf((char *)b, sizeof b, "%s", tag);
    (void)!pwrite(fd, b, sizeof b, (off_t)sec * 512);
}

static int slice_sector_is(const char *img, int slice, uint32_t sec_in_slice,
                           const char *tag) {
    filsys_edition_t e;
    memset(&e, 0, sizeof e);
    e.fd = open(img, O_RDWR);
    e.io = &filsys_io_file;
    const char *why = NULL;
    char b[512] = "";
    int r = e.fd >= 0 && filsys_label_bind(&e, slice, &why) == 0 &&
            e.io->read(&e, b, sizeof b, (off_t)sec_in_slice * 512) == 0 &&
            !strcmp(b, tag);
    if (e.io_state)
        filsys_io_release(&e);
    if (e.fd >= 0)
        close(e.fd);
    return r;
}

static int slice_write_sector(const char *img, int slice, uint32_t sec_in_slice,
                              const char *tag) {
    filsys_edition_t e;
    memset(&e, 0, sizeof e);
    e.fd = open(img, O_RDWR);
    e.io = &filsys_io_file;
    const char *why = NULL;
    uint8_t b[512];
    memset(b, 0, sizeof b);
    snprintf((char *)b, sizeof b, "%s", tag);
    int r = e.fd >= 0 && filsys_label_bind(&e, slice, &why) == 0 &&
            e.io->write(&e, b, sizeof b, (off_t)sec_in_slice * 512) == 0;
    if (e.io_state)
        filsys_io_release(&e);
    if (e.fd >= 0)
        close(e.fd);
    return r;
}

static int sector_is(const char *img, uint32_t sec, const char *tag) {
    int fd = open(img, O_RDONLY);
    char b[512] = "";
    int r = fd >= 0 && pread(fd, b, sizeof b, (off_t)sec * 512) == 512 && !strcmp(b, tag);
    if (fd >= 0)
        close(fd);
    return r;
}

static void label_remap_tests(void) {
    const char *img = "test_matrix_remap.img";
    char cmd[512], out[4096];

    /* 2.11BSD: 10 cylinders of 2 tracks of 16 sectors; the table at 304. */
    unlink(img);
    snprintf(cmd, sizeof cmd, "./disklabel.filsys -t bsd211 -g 10/2/16 -s 0:0:288 %s 2>&1", img);
    tool_out(cmd, out, sizeof out);
    int fd = open(img, O_RDWR);
    uint8_t t[512];
    memset(t, 0, sizeof t);
    /* entries {cyl, trk<<8|sec}: 37 = c1 t0 s5, 83 = c2 t1 s3; then the end */
    t[8] = 1; t[9] = 0; t[10] = 5; t[11] = 0;
    t[12] = 2; t[13] = 0; t[14] = 3; t[15] = 1;
    memset(t + 16, 0xff, 4);
    (void)!pwrite(fd, t, sizeof t, 304 * 512);
    put_sector(fd, 37, "BAD37");
    put_sector(fd, 303, "ALT37");
    put_sector(fd, 83, "BAD83");
    close(fd);
    snprintf(cmd, sizeof cmd, "./disklabel.filsys %s 2>&1", img);
    tool_out(cmd, out, sizeof out);
    ok("bad144: disklabel.filsys prints the replacements",
       strstr(out, "bad sector 37 replaced by 303") && strstr(out, "bad sector 83 replaced by 302"));
    ok("bad144: a bad sector reads from its replacement", slice_sector_is(img, 0, 37, "ALT37"));
    ok("bad144: its neighbour reads in place", slice_sector_is(img, 0, 38, ""));
    ok("bad144: a write to a bad sector lands on its replacement",
       slice_write_sector(img, 0, 83, "NEW83") && sector_is(img, 302, "NEW83") &&
       sector_is(img, 83, "BAD83"));
    {   /* a read across a bad sector is split around it */
        filsys_edition_t e;
        memset(&e, 0, sizeof e);
        e.fd = open(img, O_RDWR);
        e.io = &filsys_io_file;
        const char *why = NULL;
        static char b[3 * 512];
        int r = filsys_label_bind(&e, 0, &why) == 0 &&
                e.io->read(&e, b, sizeof b, 36 * 512) == 0 &&
                !strcmp(b + 512, "ALT37");
        filsys_io_release(&e);
        close(e.fd);
        ok("bad144: a read spanning a bad sector takes it from the replacement", r);
    }
    /* bad144(8) does not sort; the kernel's isbad() would miss 37 here */
    fd = open(img, O_RDWR);
    t[8] = 2; t[9] = 0; t[10] = 3; t[11] = 1;
    t[12] = 1; t[13] = 0; t[14] = 5; t[15] = 0;
    (void)!pwrite(fd, t, sizeof t, 304 * 512);
    put_sector(fd, 302, "ALT37b");
    close(fd);
    ok("bad144: an unsorted table (which isbad() half misses) replaces every entry",
       slice_sector_is(img, 0, 37, "ALT37b"));
    /* zeroes on the last track are no table */
    fd = open(img, O_RDWR);
    memset(t, 0, sizeof t);
    (void)!pwrite(fd, t, sizeof t, 304 * 512);
    close(fd);
    ok("bad144: a zeroed last track is no table", slice_sector_is(img, 0, 37, "BAD37"));

    /* SVR4: 20 cylinders of 2 tracks of 16 sectors; UNIX partition from 16. */
    unlink(img);
    snprintf(cmd, sizeof cmd, "./disklabel.filsys -t vtoc -g 20/2/16 -s 1:64:200 %s 2>&1", img);
    tool_out(cmd, out, sizeof out);
    fd = open(img, O_RDWR);
    uint8_t pd[512];
    (void)!pread(fd, pd, sizeof pd, (16 + 29) * 512);
    uint32_t aptr = 30 * 512;
    pd[92] = aptr & 0xff; pd[93] = aptr >> 8; pd[94] = 0; pd[95] = 0;
    pd[96] = 0x00; pd[97] = 0x08;   /* 2048 bytes */
    (void)!pwrite(fd, pd, sizeof pd, (16 + 29) * 512);
    static uint8_t a[2048];
    memset(a, 0, sizeof a);
    a[0] = 0xef; a[1] = 0xbe; a[2] = 0xad; a[3] = 0xde; a[4] = 2;
    a[8] = 1; a[10] = 2; a[12] = 600 & 0xff; a[13] = 600 >> 8;   /* bad tracks */
    a[16] = 7;                                                    /* track 7 */
    a[1028] = 1; a[1030] = 4; a[1032] = 590 & 0xff; a[1033] = 590 >> 8;
    a[1036] = 100;                                                /* sector 100 */
    (void)!pwrite(fd, a, sizeof a, (16 + 30) * 512);
    put_sector(fd, 100, "BAD100");
    put_sector(fd, 590, "ALT100");
    put_sector(fd, 115, "BAD115");
    put_sector(fd, 603, "ALT115");
    close(fd);
    snprintf(cmd, sizeof cmd, "./disklabel.filsys %s 2>&1", img);
    tool_out(cmd, out, sizeof out);
    ok("vtoc alternates: disklabel.filsys prints them",
       strstr(out, "bad sector 100 replaced by 590") &&
       strstr(out, "bad sectors 112... replaced by 600..."));
    ok("vtoc alternates: a bad sector reads from its alternate",
       slice_sector_is(img, 1, 100 - 64, "ALT100"));
    ok("vtoc alternates: a sector on a bad track reads from the alternate track",
       slice_sector_is(img, 1, 115 - 64, "ALT115"));
    ok("vtoc alternates: slice 0, the whole partition, is not remapped",
       slice_sector_is(img, 0, 100 - 16, "BAD100"));
    unlink(img);
}

/* The kind filsys_label_read finds on img ("" if none). */
static const char *label_kind_of(const char *img, filsys_label_t *t) {
    static filsys_label_t mine;
    if (!t)
        t = &mine;
    int fd = open(img, O_RDONLY);
    const char *why = NULL;
    int rc = fd >= 0 ? filsys_label_read(fd, NULL, t, &why) : -1;
    if (fd >= 0)
        close(fd);
    return rc == 0 && t->kind ? t->kind : "";
}

/* Two files hold the same bytes. */
static int files_same(const char *a, const char *b) {
    FILE *fa = fopen(a, "rb"), *fb = fopen(b, "rb");
    int same = fa && fb;
    while (same) {
        int ca = getc(fa), cb = getc(fb);
        same = ca == cb;
        if (ca == EOF)
            break;
    }
    if (fa)
        fclose(fa);
    if (fb)
        fclose(fb);
    return same;
}

/* Running the command disklabel.filsys prints for img gives img back byte
 * for byte. */
static int label_reprint_same(const char *img) {
    char cmd[1024], out[4096];
    snprintf(cmd, sizeof cmd, "cp %s %s.orig && ./disklabel.filsys %s", img, img, img);
    tool_out(cmd, out, sizeof out);
    last_line(out);
    char *p = strstr(out, "disklabel.filsys -");
    if (!p)
        return 0;
    char *nl = strchr(p, '\n');
    if (nl)
        *nl = '\0';
    snprintf(cmd, sizeof cmd, "./%s >/dev/null 2>&1; echo rc=$?", p);
    tool_out(cmd, out, sizeof out);
    char orig[1024];
    snprintf(orig, sizeof orig, "%s.orig", img);
    int same = strstr(out, "rc=0") && files_same(img, orig);   /* not cmp(1): */
    unlink(orig);                  /* diffutils is not in every distribution's base */
    return same;
}

/* A blank image of `bytes` with the label `args` written on it. */
static int label_blank(const char *img, uint64_t bytes, const char *args) {
    char cmd[512], out[2048];
    unlink(img);
    int fd = open(img, O_RDWR | O_CREAT | O_TRUNC, 0666);
    int made = fd >= 0 && ftruncate(fd, (off_t)bytes) == 0;
    if (fd >= 0)
        close(fd);
    snprintf(cmd, sizeof cmd, "./disklabel.filsys %s %s 2>&1; echo rc=$?", args, img);
    tool_out(cmd, out, sizeof out);
    return made && strstr(out, "rc=0") != NULL;
}

/* The label `args` written over what img already holds. */
static int label_blank_keep(const char *img, const char *args) {
    char cmd[512], out[2048];
    snprintf(cmd, sizeof cmd, "./disklabel.filsys %s %s 2>&1; echo rc=$?", args, img);
    tool_out(cmd, out, sizeof out);
    return strstr(out, "rc=0") != NULL;
}

/* Flip one byte at off: the label's checksum (or CRC) must catch it. */
static int label_corrupt_refused(const char *img, uint64_t off) {
    int fd = open(img, O_RDWR);
    uint8_t b = 0;
    int good = fd >= 0 && pread(fd, &b, 1, (off_t)off) == 1;
    b ^= 0x40;
    good = good && pwrite(fd, &b, 1, (off_t)off) == 1;
    filsys_label_t t;
    const char *why = NULL;
    good = good && filsys_label_read(fd, NULL, &t, &why) == -EINVAL && why;
    if (fd >= 0)
        close(fd);
    return good;
}

/* The Sun SMI label, the Solaris x86 VTOC, the 4.4BSD disklabel bare and in
 * the FreeBSD, OpenBSD and NetBSD MBR partitions, and DragonFly's
 * disklabel64: each written from nothing, found with no kind named, used
 * for a filesystem, written again to the same bytes, and refused when its
 * checksum is wrong. */
/* The kind named by the user overrides autodetection, in the library and
 * in every tool: a FreeBSD disk read as NetBSD's (offsets taken as sectors
 * of the disk) or as its MBR, a kind that is not there refused, "none" the
 * flat image. */
static void label_named_tests(char *cmd, size_t ncmd, char *out, size_t nout) {
    const char *img = "test_matrix_lf_named.img";
    int good = label_blank(img, 8 << 20, "-t freebsd -s 0:100:6000 -s 1:7000:");
    snprintf(cmd, ncmd, "./mkfs.filsys -v v7 -S 0 -L freebsd %s >/dev/null 2>&1; echo rc=$?",
             img);
    tool_out(cmd, out, nout);
    good = good && strstr(out, "rc=0");
    ok("named label: mkfs.filsys -L freebsd -S 0", good);

    filsys_label_t t, f;
    const char *why = NULL;
    int fd = open(img, O_RDONLY);
    int rf = fd >= 0 ? filsys_label_read(fd, "freebsd", &f, &why) : -1;
    int rn = fd >= 0 ? filsys_label_read(fd, "netbsd", &t, &why) : -1;
    ok("named label: a FreeBSD label read as netbsd takes its offsets as the disk's",
       good && rf == 0 && rn == 0 && !strcmp(t.kind, "netbsd") && f.start[0] == 100 &&
       t.start[0] == 100 - f.base && t.base == f.base);
    int rm = fd >= 0 ? filsys_label_read(fd, "mbr", &t, &why) : -1;
    ok("named label: the same disk read as its MBR",
       rm == 0 && !strcmp(t.kind, "mbr") && t.start[1] == f.base && t.type[1] == 0xA5);
    why = NULL;
    int rs = fd >= 0 ? filsys_label_read(fd, "smi", &t, &why) : 0;
    ok("named label: a kind that is not on the disk is refused",
       rs == -ENOENT && why && strstr(why, "no smi disk label"));
    why = NULL;
    int rb = fd >= 0 ? filsys_label_read(fd, "bogus", &t, &why) : 0;
    ok("named label: an unknown kind is refused", rb == -EINVAL && why);
    int sl = FILSYS_SLICE_NONE;
    int rp = fd >= 0 ? filsys_label_pick(fd, "none", FILSYS_UNIX, &sl, &why) : -1;
    int rq = fd >= 0 ? filsys_label_read(fd, "none", &t, &why) : 0;
    ok("named label: none is the flat image, the label ignored",
       rp == 0 && sl == FILSYS_SLICE_NONE && rq == -ENOENT);
    if (fd >= 0)
        close(fd);

    snprintf(cmd, ncmd, "./fsck.filsys -n -L freebsd %s 2>&1; "
             "./fsck.filsys -n -L smi %s 2>&1; echo rc=$?", img, img);
    tool_out(cmd, out, nout);
    ok("named label: fsck.filsys -L reads that kind, and refuses one not there",
       strstr(out, "(slice 0)") && strstr(out, "errors=0") &&
       strstr(out, "no smi disk label") && strstr(out, "rc=1"));
    snprintf(cmd, ncmd, "./findfs.filsys -L freebsd %s 2>&1", img);
    tool_out(cmd, out, nout);
    ok("named label: findfs.filsys -L gives the kind to mount.filsys",
       strstr(out, "-o slice=0,label=freebsd") != NULL);
    snprintf(cmd, ncmd, "./disklabel.filsys -L mbr %s 2>&1", img);
    tool_out(cmd, out, nout);
    ok("named label: disklabel.filsys -L mbr prints the MBR under the label",
       strstr(out, ": mbr disk label") && strstr(out, "-t mbr"));
    unlink(img);
}

/* A sector the 3B2 label's defect map replaces is read and written at its
 * replacement: here the one holding the slice's superblock. */
static void label_3b2_defect_tests(void) {
    const char *img = "test_matrix_b32.img";
    char out[2048];
    int made = label_blank(img, 8 << 20, "-t 3b2 -g 256/2/32 -s 0:128:8000");
    /* The map in sector 4: sector 129 (cylinder 2, head 0, sector 1) is
     * replaced by sector 70 (cylinder 1, head 0, sector 6). */
    uint8_t where[8] = { 0, 0, 0, 4, 0, 0, 2, 0 }, map[512], a[512], b[512];
    static const uint8_t entry[8] = { 0, 2, 0, 1, 0, 1, 0, 6 }, zero[512];
    memset(map, 0xff, sizeof map);
    memcpy(map, entry, sizeof entry);
    int fd = open(img, O_RDWR);
    made = made && fd >= 0 && pwrite(fd, where, 8, 60) == 8 &&
           pwrite(fd, map, sizeof map, 4 * 512) == 512;
    run_fmt(out, sizeof out, "./mkfs.filsys -v v7 -S 0 %s 2>&1 && ./fsck.filsys %s 2>&1; "
            "echo rc=$?", img, img);
    ok("3b2 label: a filesystem over a replaced sector", made && strstr(out, "rc=0"));
    ok("3b2 label: written at the replacement, not at the bad sector",
       made && pread(fd, a, 512, 70 * 512) == 512 && pread(fd, b, 512, 129 * 512) == 512 &&
       memcmp(a, zero, 512) && !memcmp(b, zero, 512));
    run_fmt(out, sizeof out, "./disklabel.filsys %s 2>&1", img);
    ok("3b2 label: the replacement is listed",
       strstr(out, "bad sector 129 replaced by 70") != NULL);
    map[3] = 40;                                  /* no such sector on a track */
    made = made && pwrite(fd, map, sizeof map, 4 * 512) == 512;
    run_fmt(out, sizeof out, "./disklabel.filsys %s 2>&1; echo rc=$?", img);
    ok("3b2 label: an entry outside the geometry is refused",
       made && strstr(out, "does not fit") && strstr(out, "rc=1"));
    if (fd >= 0)
        close(fd);
    unlink(img);
}

static void label_family_tests(void) {
    static const struct {
        const char *kind, *args;
        int slice;
        uint64_t sum;            /* a byte the label's checksum covers */
    } k[] = {
        { "3b2",       "-t 3b2 -g 256/2/32 -s 0:128:8000:2 -s 1:8128::4", 0, 65 * 512 + 12 },
        { "smi",       "-t smi -g 256/2/32 -s 0:4c:4096 -s 1:200c:", 0, 444 },
        { "solaris",   "-t solaris -g 256/2/32 -s 0:200:4096 -s 1:5000:", 0, 33 * 512 + 76 },
        { "bsd",       "-t bsd -s 0:64:8000 -s 1:8064:", 0, 512 + 148 },
        { "freebsd",   "-t freebsd -s 0:100:6000 -s 1:7000:", 1, 64 * 512 + 148 },
        { "openbsd",   "-t openbsd -s 0:128:8000 -s 4:8128:", 4, 64 * 512 + 148 },
        { "netbsd",    "-t netbsd -s 0:128:8000 -s 4:8128:", 0, 64 * 512 + 148 },
        { "dragonfly", "-t dragonfly -s 0:256:8000 -s 1:8256:", 1, 64 * 512 + 712 },
    };
    char what[96], img[96];
    for (size_t i = 0; i < sizeof k / sizeof k[0]; i++) {
        snprintf(what, sizeof what, "%s label", k[i].kind);
        snprintf(img, sizeof img, "test_matrix_lf_%s.img", k[i].kind);
        label_e2e(what, img, 8 << 20, k[i].args, "-v v7", FILSYS_V7, k[i].slice);
        int made = label_blank(img, 8 << 20, k[i].args);
        snprintf(what, sizeof what, "%s label: found with no kind named", k[i].kind);
        ok(what, made && !strcmp(label_kind_of(img, NULL), k[i].kind));
        snprintf(what, sizeof what, "%s label: its printed command writes it again, "
                 "byte for byte", k[i].kind);
        ok(what, made && label_reprint_same(img));
        snprintf(what, sizeof what, "%s label: a damaged one is refused", k[i].kind);
        ok(what, made && label_corrupt_refused(img, k[i].sum));
        unlink(img);
    }

    char cmd[512], out[2048];
    label_named_tests(cmd, sizeof cmd, out, sizeof out);

    /* A slice and the raw partition holding it from the same sector: the
     * filesystem is found once, in the slice. */
    const char *img2 = "test_matrix_lf_raw.img";
    int good = label_blank(img2, 8 << 20, "-t bsd -s 0:16:8000 -s 2:16:16368");
    snprintf(cmd, sizeof cmd, "./mkfs.filsys -v v7 -S 0 %s >/dev/null 2>&1 && "
             "./fsck.filsys -n %s 2>&1", img2, img2);
    tool_out(cmd, out, sizeof out);
    ok("bsd label: a filesystem in a and in the raw c at one start is found in a",
       good && strstr(out, "(slice 0)") && strstr(out, "errors=0"));

    /* A big-endian 4.4BSD label in sector 0 at byte 64, as on the VAX and
     * the Alpha (by hand: no writer makes one new): found, and written
     * again where it lies, in its byte order. */
    good = label_blank(img2, 4 << 20, "-t mbr -s 1:63:100");   /* any bytes in sector 0 */
    int fd = open(img2, O_RDWR);
    uint8_t l[512];
    memset(l, 0, sizeof l);
    bo_put32be(l, 0x82564557u);
    bo_put32be(l + 132, 0x82564557u);
    bo_put32be(l + 40, 512);
    bo_put32be(l + 44, 32);
    bo_put32be(l + 48, 4);
    bo_put32be(l + 52, 64);
    bo_put32be(l + 56, 128);
    bo_put32be(l + 60, 8192);
    bo_put16be(l + 138, 3);
    bo_put32be(l + 148, 4000);          /* a: 4000 at 100 */
    bo_put32be(l + 152, 100);
    l[160] = 7;
    bo_put32be(l + 180, 8192);          /* c: the disk */
    uint16_t x = 0;
    for (int i = 0; i < 148 + 48; i += 2)
        x ^= bo_get16be(l + i);
    bo_put16be(l + 136, x);
    uint8_t zero[512];
    memset(zero, 0, sizeof zero);
    good = good && fd >= 0 && pwrite(fd, zero, 512, 0) == 512 &&
           pwrite(fd, l, 196, 64) == 196;
    if (fd >= 0)
        close(fd);
    filsys_label_t t;
    good = good && !strcmp(label_kind_of(img2, &t), "bsd") && t.big && t.at == 64 &&
           t.mask == 5 && t.start[0] == 100 && t.size[0] == 4000 && t.sects == 32;
    ok("bsd label: big-endian, in sector 0 at byte 64 (VAX, Alpha)", good);
    ok("bsd label: the VAX-placed big-endian label is written again byte for byte",
       good && label_reprint_same(img2));
    unlink(img2);

    /* OpenBSD's 48-bit sizes: p_sizeh is the high 16 bits. */
    good = label_blank(img2, 8 << 20, "-t openbsd -s 0:128:8000");
    fd = open(img2, O_RDWR);
    good = good && fd >= 0 && pread(fd, l, 512, 64 * 512) == 512;
    if (good) {
        bo_put16le(l + 148 + 10, 1);
        bo_put16le(l + 136, 0);
        x = 0;
        for (int i = 0; i < 148 + 16 * bo_get16le(l + 138); i += 2)
            x ^= bo_get16le(l + i);
        bo_put16le(l + 136, x);
        good = pwrite(fd, l, 512, 64 * 512) == 512;
    }
    if (fd >= 0)
        close(fd);
    good = good && !strcmp(label_kind_of(img2, &t), "openbsd") &&
           t.size[0] == (1ull << 32) + 8000;
    ok("openbsd label: a 48-bit partition size", good);
    unlink(img2);

    /* A new label goes into the MBR partition of its kind already on the
     * disk, and the disk's other entries stay (OpenBSD's miniroot: an EFI
     * partition at 64, the OpenBSD one at 1024, the label zeroed). */
    good = label_blank(img2, 8 << 20, "-t mbr -s 1:64:960:0xEF -s 4:1024::0xA6");
    good = good && label_blank_keep(img2, "-t openbsd -s 0:1024:8000");
    good = good && !strcmp(label_kind_of(img2, &t), "openbsd") && t.base == 1024;
    fd = open(img2, O_RDONLY);
    good = good && fd >= 0 && pread(fd, l, 512, 0) == 512 && l[446 + 4] == 0xEF &&
           bo_get32le(l + 446 + 8) == 64 && l[446 + 48 + 4] == 0xA6;
    if (fd >= 0)
        close(fd);
    ok("openbsd label: written into the disk's 0xA6 partition, the EFI entry kept", good);
    unlink(img2);

    /* MBR id 0x82 is Linux swap as well as old Solaris: without a sane
     * VTOC in it, the disk is a plain MBR. */
    good = label_blank(img2, 4 << 20, "-t mbr -s 1:63:2000:0x82");
    ok("mbr id 0x82 with no VTOC is a plain MBR, not Solaris",
       good && !strcmp(label_kind_of(img2, NULL), "mbr"));
    unlink(img2);

    /* Real disks, when FILSYS_LABEL_IMAGES names a directory holding them
     * (prebsd's images/, fetched by `prebsd -f disk-labels`): each label is
     * found with no kind named, its slice a holds a UFS superblock where the
     * label says, and its printed command writes it again byte for byte (on
     * a copy).  NetBSD's i386 floppy has no label (a 0x82564557 in its boot
     * code, without d_magic2). */
    const char *dir = getenv("FILSYS_LABEL_IMAGES");
    if (!dir)
        return;
    static const struct {
        const char *file, *kind;
        uint64_t a, sb;          /* slice a's sector; the superblock's byte in it */
        uint32_t magic;
    } r[] = {
        { "label-openbsd77-amd64.img", "openbsd", 1024, 8192 + 1372, 0x011954 },
        { "label-openbsd77-i386.img", "bsd", 0, 8192 + 1372, 0x011954 },
        { "label-openbsd77-sparc64.img", "smi", 0, 8192 + 1372, 0x54190100 },
        { "label-netbsd111-sparc.img", "smi", 0, 8192 + 1372, 0x54190100 },
        { "label-netbsd111-amd64.img", "netbsd", 2048, 8192 + 1372, 0x19012038 },
        { "label-freebsd145-i386.img", "freebsd", 17, 65536 + 1372, 0x19540119 },
        { "label-dragonfly642.img", "dragonfly", 260096, 8192 + 1372, 0x011954 },
        { "label-netbsd111-i386.img", NULL, 0, 0, 0 },
    };
    for (size_t i = 0; i < sizeof r / sizeof r[0]; i++) {
        char path[1024], copy[] = "test_matrix_lf_real.img";
        snprintf(path, sizeof path, "%s/%s", dir, r[i].file);
        if (access(path, R_OK)) {
            snprintf(what, sizeof what, "real %s", r[i].file);
            skip(what, "the image is not in the label directory");
            continue;
        }
        if (!r[i].kind) {
            snprintf(what, sizeof what, "real %s: no label", r[i].file);
            fd = open(path, O_RDONLY);
            ok(what, fd >= 0 && filsys_label_read(fd, NULL, &t, NULL) == -ENOENT);
            if (fd >= 0)
                close(fd);
            continue;
        }
        snprintf(what, sizeof what, "real %s: the %s label, slice a's superblock", r[i].file,
                 r[i].kind);
        uint8_t m[4];
        fd = open(path, O_RDONLY);
        good = !strcmp(label_kind_of(path, &t), r[i].kind) && (t.mask & 1) &&
               t.start[0] == r[i].a && fd >= 0 &&
               pread(fd, m, 4, (off_t)(r[i].a * 512 + r[i].sb)) == 4 &&
               bo_get32le(m) == r[i].magic;
        if (fd >= 0)
            close(fd);
        ok(what, good);
        char ccmd[sizeof path + 64];       /* cp, as every system has it */
        snprintf(ccmd, sizeof ccmd, "cp %s %s", path, copy);
        tool_out(ccmd, out, sizeof out);
        snprintf(what, sizeof what, "real %s: written again byte for byte", r[i].file);
        ok(what, label_reprint_same(copy));
        unlink(copy);
        /* Named, the MBR under a label in an MBR partition is read instead. */
        if (t.base) {
            filsys_label_t mb;
            fd = open(path, O_RDONLY);
            int rm = fd >= 0 ? filsys_label_read(fd, "mbr", &mb, NULL) : -1;
            int hit = 0;
            for (int s = 1; rm == 0 && s <= 4; s++)
                hit |= (mb.mask & (1 << s)) && mb.start[s] == t.base;
            if (fd >= 0)
                close(fd);
            snprintf(what, sizeof what, "real %s: named mbr, the MBR under it", r[i].file);
            ok(what, rm == 0 && hit);
        }
    }
}

/* filsys_dev.c's whole-sector I/O, which a raw disk on the BSDs, macOS
 * and illumos needs, checked on files against plain pread/pwrite: random
 * pieces at random bytes, for sectors of 512, 2048 (a CD) and 4096, across
 * the bounce buffer's edge and past the end. */
static void sector_io_tests(void) {
    static const uint32_t ss[] = { 512, 2048, 4096 };
    const char *a = "test_matrix_sio_a.img", *b = "test_matrix_sio_b.img";
    enum { LEN = 49 * 4096 };          /* whole sectors, as a disk is */
    static uint8_t buf[LEN], got[LEN + 4096], want[LEN + 4096];
    uint32_t seed = 12345;
    for (size_t k = 0; k < sizeof ss / sizeof ss[0]; k++) {
        int fa = open(a, O_RDWR | O_CREAT | O_TRUNC, 0644);
        int fb = open(b, O_RDWR | O_CREAT | O_TRUNC, 0644);
        int good = fa >= 0 && fb >= 0;
        for (size_t i = 0; i < LEN; i++)
            buf[i] = (uint8_t)(i * 7 + k);
        good = good && pwrite(fa, buf, LEN, 0) == LEN && pwrite(fb, buf, LEN, 0) == LEN;
        for (int it = 0; good && it < 400; it++) {
            seed = seed * 1103515245u + 12345u;
            uint64_t off = (seed >> 8) % LEN;
            seed = seed * 1103515245u + 12345u;
            size_t n = 1 + (seed >> 8) % (it % 10 == 0 ? 40000 : 3000);
            if (off + n > LEN)                  /* writes stay inside the file */
                n = LEN - off;
            for (size_t i = 0; i < n; i++)
                got[i] = (uint8_t)(seed + i);
            good = pwrite(fa, got, n, (off_t)off) == (ssize_t)n &&
                   filsys_pwrite_sect(fb, got, n, off, ss[k]) == (ssize_t)n;
            /* a read that may run past the end */
            seed = seed * 1103515245u + 12345u;
            off = (seed >> 8) % (LEN + 100);
            n = 1 + (seed >> 4) % 20000;
            ssize_t ra = pread(fa, want, n, (off_t)off);
            ssize_t rb = filsys_pread_sect(fb, got, n, off, ss[k]);
            good = good && ra == rb && (ra <= 0 || !memcmp(want, got, (size_t)ra));
        }
        struct stat sa, sb;
        good = good && !fstat(fa, &sa) && !fstat(fb, &sb) && sa.st_size == sb.st_size &&
               pread(fa, want, LEN, 0) == LEN && pread(fb, got, LEN, 0) == LEN &&
               !memcmp(want, got, LEN);
        if (fa >= 0)
            close(fa);
        if (fb >= 0)
            close(fb);
        char what[96];
        snprintf(what, sizeof what, "whole-sector I/O of %u bytes = plain pread/pwrite", ss[k]);
        ok(what, good);
    }
    unlink(a);
    unlink(b);
    uint64_t sz = 0;
    uint32_t sect = 0;
    int fd = open("test_matrix_sio_c.img", O_RDWR | O_CREAT | O_TRUNC, 0644);
    ok("filsys_dev_size and filsys_dev_sector on a file",
       fd >= 0 && ftruncate(fd, 123456) == 0 && filsys_dev_size(fd, &sz) == 0 &&
       sz == 123456 && filsys_dev_sector(fd, &sect) == 0 && sect == 512);
    if (fd >= 0)
        close(fd);
    unlink("test_matrix_sio_c.img");
}

/* A "dlV2" label with one bad sector (1000) over the dlV3 one on fd, the
 * four copies 15 blocks of 512 bytes apart.  Offsets: disk_label.h. */
static int next_make_v2(int fd) {
    enum { NX = 7240, CK = 0x1c46, BAD = 0x22e };
    uint8_t *l = malloc(NX);
    int rc = l && pread(fd, l, NX, 0) == NX ? 0 : -1;
    if (!rc) {
        memcpy(l, "dlV2", 4);
        bo_put32be(l + 0x64, 32);       /* sectors a track */
        bo_put16be(l + 0x74, 4);        /* alternate groups */
        bo_put16be(l + 0x76, 256);      /* sectors a group */
        bo_put16be(l + 0x78, 16);       /* alternates a group */
        bo_put16be(l + 0x7a, 64);       /* their offset */
        memset(l + BAD, 0, CK - BAD);
        bo_put32be(l + BAD, 1000);
        bo_put32be(l + BAD + 4, 0xffffffffu);
        bo_put32be(l + 4, 0);
        bo_put16be(l + CK, 0);
        uint32_t sum = 0;
        for (size_t i = 0; i + 1 < NX; i += 2)
            sum += bo_get16be(l + i);
        sum = (sum >> 16) + (sum & 0xffff);
        if (sum > 65535)
            sum -= 65535;
        bo_put16be(l + CK, (uint16_t)sum);
        for (int i = 0; i < 4 && !rc; i++) {
            bo_put32be(l + 4, (uint32_t)i * 15);
            rc = pwrite(fd, l, NX, (off_t)i * 15 * 512) == NX ? 0 : -1;
        }
    }
    free(l);
    return rc;
}

/* The boot code at sector `at` of fd is `boot`. */
static int next_boot_at(int fd, uint32_t at, const uint8_t *boot, size_t n) {
    uint8_t *got = malloc(n);
    int same = got && pread(fd, got, n, (off_t)at * 512) == (ssize_t)n && !memcmp(got, boot, n);
    free(got);
    return same;
}

/* An optical disk's label, as NeXT's od driver keeps it: copies at blocks 0
 * and 246880 of 1024 bytes, the dlV3 bad-block table behind each.  Block 1000
 * is bad. */
static void label_next_optical_test(void) {
    enum { COPY1 = 246880, BLOCKS = 246960 };
    const char *img = "test_matrix_nextod.img";
    int fd = open(img, O_RDWR | O_CREAT | O_TRUNC, 0666);
    uint8_t *l = calloc(1, 560), *tab = calloc(1, 12288), *got = malloc(12288);
    filsys_label_t *rd = calloc(1, sizeof *rd), *spec = calloc(1, sizeof *spec);
    int made = fd >= 0 && l && tab && got && rd && spec &&
               ftruncate(fd, (off_t)BLOCKS * 1024) == 0;
    if (made) {
        memcpy(l, "dlV3", 4);
        memcpy(l + 0x44, "removable_rw_optical", 20);
        bo_put32be(l + 0x5c, 1024);
        bo_put32be(l + 0x60, 15);                  /* heads */
        bo_put32be(l + 0x64, 16);                  /* sectors a track */
        bo_put32be(l + 0x68, 1029);                /* cylinders */
        bo_put16be(l + 0x70, 256);                 /* front porch */
        bo_put16be(l + 0x74, 154);
        bo_put16be(l + 0x76, 1600);
        bo_put16be(l + 0x78, 16);
        bo_put16be(l + 0x7a, 784);
        memset(l + 0xbe, 0xff, 8 * 46);            /* no partitions */
        bo_put32be(l + 0xbe, 0);
        bo_put32be(l + 0xbe + 4, 243936);
        bo_put32be(l + 0x7c, 80);                  /* boot places, as disktab's */
        bo_put32be(l + 0x80, 168);
        bo_put32be(tab, 1000);
        bo_put32be(tab + 4, 0xffffffffu);
        for (int i = 0; i < 2 && made; i++) {
            off_t at = (off_t)(i ? COPY1 : 0) * 1024;
            bo_put32be(l + 4, i ? COPY1 : 0);
            bo_put16be(l + 558, 0);
            uint32_t sum = 0;
            for (int k = 0; k < 560; k += 2)
                sum += k == 4 || k == 6 ? 0 : bo_get16be(l + k);
            sum = (sum >> 16) + (sum & 0xffff);
            if (sum > 65535)
                sum -= 65535;
            bo_put16be(l + 558, (uint16_t)sum);
            made = pwrite(fd, l, 560, at) == 560 &&
                   pwrite(fd, tab, 12288, at + 4096) == 12288;
        }
    }
    const char *why = NULL;
    ok("next optical: the bad sector of the table behind the label is replaced",
       made && filsys_label_read(fd, NULL, rd, &why) == 0 && rd->start[0] == 512 &&
       rd->nremap == 1 && rd->remap[0].bad == 2000 && rd->remap[0].len == 2 &&
       rd->remap[0].alt == (256 + 784) * 2);
    ok("next optical: the second copy serves when the first is gone",
       made && pwrite(fd, "x", 1, 0) == 1 &&
       filsys_label_read(fd, NULL, rd, &why) == 0 && rd->nremap == 1);
    if (made) {
        spec->mask = 1;
        spec->start[0] = 512;
        spec->size[0] = 400000;
    }
    ok("next optical: a rewrite puts two copies back and keeps the table",
       made && filsys_label_write(fd, "next", spec, &why) == 0 &&
       pread(fd, got, 4, 0) == 4 && !memcmp(got, "dlV3", 4) &&
       pread(fd, got, 12288, 4096) == 12288 && !memcmp(got, tab, 12288) &&
       pread(fd, got, 12288, (off_t)COPY1 * 1024 + 4096) == 12288 && !memcmp(got, tab, 12288) &&
       filsys_label_read(fd, NULL, rd, &why) == 0 && rd->size[0] == 400000 && rd->nremap == 1);
    if (made)
        spec->size[0] = 494000;
    ok("next optical: a slice over the second copy is refused",
       made && filsys_label_write(fd, "next", spec, &why) != 0);
    if (fd >= 0)
        close(fd);
    unlink(img);
    free(l);
    free(tab);
    free(got);
    free(rd);
    free(spec);
}

/* NeXTSTEP's fast link: a volume of the old inode form with a link's target in
 * the inode and IC_FASTLINK set.  Made from a big-endian 4.4BSD volume's short
 * link; the old form has no d_type byte, so the root's are cleared. */
static void next_fastlink_test(void) {
    const char *img = "test_matrix_nextlink.img", *target = "private/dev-of-next";
    filsys_t *fs = NULL;
    const char *err = NULL;
    unlink(img);
    /* One newfs's layout on every host: what is patched below depends on it. */
    const char *mk[] = { "./mkfs.filsys", "-v", "ufs1", "-T", "openbsd", "-a", "sparc",
                         img, "8000", NULL };
    char *said = malloc(1024);
    int made = said && run_argv(mk, said, 1024) == 0 &&
               filsys_open_arch(&fs, FILSYS_UFS1, img, 0, 0, 0, 0, NULL, NULL, 0, NULL,
                                1, &err) == 0 &&
               filsys_symlink(fs, target, "/dev") == 0;
    if (fs)
        filsys_close(fs);
    /* The target lies at byte 40 of its inode; the flags are at 100. */
    size_t n = 8000 * 512, len = strlen(target), at = 0;
    uint8_t *b = malloc(n);
    int fd = open(img, O_RDWR);
    made = made && b && fd >= 0 && pread(fd, b, n, 0) == (ssize_t)n;
    for (size_t i = 40; made && !at && i + len < n; i += 4)
        if (!memcmp(b + i, target, len))
            at = i - 40;
    const byte_order_ops_t *bo = &bo_be;
    uint8_t w[8];
    /* The root's first chunk: "." is inode 2, 12 bytes, a directory. */
    static const uint8_t dot[] = { 0, 0, 0, 2, 0, 12, 4, 1, '.' };
    size_t dir = 0;
    for (size_t i = 0; made && !dir && i + 512 <= n; i += 512)
        if (!memcmp(b + i, dot, sizeof dot))
            dir = i;
    made = made && dir;
    for (size_t e = 0; made && e + 8 < 512; e += bo_get16be(b + dir + e + 4)) {
        made = pwrite(fd, "", 1, (off_t)(dir + e + 6)) == 1 && bo_get16be(b + dir + e + 4);
    }
    free(b);
    bo->put32(w, 1);
    made = made && at && pwrite(fd, w, 4, (off_t)at + 100) == 4;
    bo->put32(w, 0);                  /* fs_maxsymlinklen 0 */
    bo->put32(w + 4, 0xffffffffu);    /* fs_inodefmt -1 */
    made = made && pwrite(fd, w, 8, 8192 + 1320) == 8;
    if (fd >= 0)
        close(fd);
    char got[64] = "";
    fs = NULL;
    made = made && filsys_open_arch(&fs, FILSYS_UFS1, img, 0, 0, 0, 0, NULL, NULL, 0, NULL,
                                    1, &err) == 0;
    ok("next fast link: its target is read from the inode",
       made && filsys_readlink(fs, "/dev", got, sizeof got) == (ssize_t)len && !memcmp(got, target, len));
    ok("next fast link: a chmod keeps the target",
       made && filsys_chmod(fs, "/dev", 0700) == 0 &&
       filsys_readlink(fs, "/dev", got, sizeof got) == (ssize_t)len && !memcmp(got, target, len));
    ok("next fast link: the check is clean with it", made && fsck_is_clean("ufs1", img));
    ok("next fast link: removing it frees no block of another's",
       made && filsys_unlink(fs, "/dev", 0) == 0);
    if (fs)
        filsys_close(fs);
    ok("next fast link: the check is clean without it", made && fsck_is_clean("ufs1", img));

    /* NeXT's units: fs_fsbtodb 0, so di_blocks counts 2048-byte blocks, and
     * directory chunks of 1024.  The root is restated to suit: its count, its
     * size and its last entry, which now ends the 1024. */
    uint8_t *head = malloc(2048);
    fd = open(img, O_RDWR);
    made = made && head && fd >= 0 && pread(fd, head, 2048, 8192) == 2048 &&
           bo->get32(head + 52) == 2048 && bo->get32(head + 100) == 2;
    off_t itab = made ? (off_t)bo->get32(head + 16) * 2048 : 0;
    made = made && pread(fd, w, 4, itab + 2 * 128 + 104) == 4;
    bo->put32(w + 4, 0);
    made = made && pwrite(fd, w + 4, 4, 8192 + 100) == 4;
    bo->put32(w, bo->get32(w) / 4);
    made = made && pwrite(fd, w, 4, itab + 2 * 128 + 104) == 4;
    bo->put32(w, 0);
    bo->put32(w + 4, 1024);
    made = made && pwrite(fd, w, 8, itab + 2 * 128 + 8) == 8;
    for (off_t e = (off_t)dir; made; ) {
        made = pread(fd, w, 6, e) == 6 && bo->get16(w + 4) >= 8;
        if (!made || e + bo->get16(w + 4) >= (off_t)dir + 512) {
            bo->put16(w + 4, (uint16_t)(bo->get16(w + 4) + 512));
            made = made && pwrite(fd, w + 4, 2, e + 4) == 2;
            break;
        }
        e += bo->get16(w + 4);
    }
    static const char page[2048] = "NeXT";
    uint32_t ino = 0;
    fs = NULL;
    made = made && filsys_open_arch(&fs, FILSYS_UFS1, img, 0, 0, 0, 0, NULL, NULL, 0, NULL,
                                    1, &err) == 0 &&
           filsys_create(fs, "/f", 0100644, 0, 0, &ino) == 0 &&
           filsys_write(fs, "/f", page, sizeof page, 0) == (ssize_t)sizeof page &&
           filsys_mkdir(fs, "/d", 0755, 0, 0) == 0 &&
           filsys_symlink(fs, target, "/l") == 0;
    char again[64];
    ok("next units: a new short link is read back",
       made && filsys_readlink(fs, "/l", again, sizeof again) == (ssize_t)len &&
       !memcmp(again, target, len));
    uint32_t lino = 0;
    filsys_inode_t lip;
    if (made && filsys_lookup(fs, "/l", &lino, &lip))
        lino = 0;
    filsys_stat_t st;
    ok("next units: a file of one 2048-byte block is 2048 bytes to stat",
       made && filsys_stat_ino(fs, ino, &st) == 0 && st.bytes == 2048);
    if (fs)
        filsys_close(fs);
    ok("next units: and one block in its inode, as NeXT counts",
       made && ino < 128 && pread(fd, w, 4, itab + (off_t)ino * 128 + 104) == 4 &&
       bo->get32(w) == 1);
    static uint8_t raw[128];
    ok("next units: and lies in its inode under NeXT's flag, with no block",
       made && lino && lino < 128 && pread(fd, raw, sizeof raw, itab + (off_t)lino * 128) == 128 &&
       bo->get32(raw + 100) == 1 && bo->get32(raw + 104) == 0 &&
       !memcmp(raw + 40, target, len));
    ok("next units: the check is clean", made && fsck_is_clean("ufs1", img));
    free(head);
    if (fd >= 0)
        close(fd);
    free(said);
    unlink(img);
}

/* NeXT's label: four copies at the drive's 512-byte blocks, big-endian; a
 * damaged first copy is passed over; nothing may lie under the copies; boot
 * code goes to the label's two places; a dlV2 label's bad sectors are
 * replaced and kept.  tools/judge/next-label.sh tries it against NeXT's own
 * driver code. */
static void label_next_test(void) {
    const char *img = "test_matrix_nextlabel.img";
    enum { BOOT = 3000 };
    int fd = open(img, O_RDWR | O_CREAT | O_TRUNC, 0666);
    uint8_t *boot = malloc(BOOT), b[4] = {0}, n[4] = {0};
    filsys_label_t *spec = calloc(1, sizeof *spec), *rd = calloc(1, sizeof *rd);
    if (fd < 0 || !boot || !spec || !rd || ftruncate(fd, 8192 * 512)) {
        ok("next label test set up", 0);
        goto out;
    }
    for (int i = 0; i < BOOT; i++)
        boot[i] = (uint8_t)(i * 7 + 1);
    spec->mask = 3;
    spec->start[0] = 320;   spec->size[0] = 4000;
    spec->start[1] = 4320;
    spec->boot = boot;      spec->bootlen = BOOT;
    const char *why = NULL;
    int rc = filsys_label_write(fd, "next", spec, &why);
    ok("next label written by the library", rc == 0);
    ok("next: dlV3 at byte 0, the second copy at block 15 and naming it",
       rc == 0 && pread(fd, b, 4, 0) == 4 && !memcmp(b, "dlV3", 4) &&
       pread(fd, n, 4, 15 * 512 + 4) == 4 && bo_get32be(n) == 15);
    ok("next label reads back: a 320+4000, b to the end",
       rc == 0 && filsys_label_read(fd, NULL, rd, &why) == 0 && !strcmp(rd->kind, "next") &&
       rd->mask == 3 && rd->start[0] == 320 && rd->size[0] == 4000 && rd->start[1] == 4320 &&
       rd->size[1] == 8192 - 4320);
    ok("next: boot code at 32 and 96 kilobytes, the first place reported",
       rc == 0 && rd->bootat == 64 && next_boot_at(fd, 64, boot, BOOT) &&
       next_boot_at(fd, 192, boot, BOOT));
    ok("next: a damaged first copy is passed over",
       rc == 0 && pwrite(fd, "x", 1, 100) == 1 &&
       filsys_label_read(fd, NULL, rd, &why) == 0 && !strcmp(rd->kind, "next") && rd->mask == 3);

    spec->boot = NULL;
    spec->bootlen = 0;
    rc = filsys_label_write(fd, "next", spec, &why) || next_make_v2(fd);
    ok("next: a dlV2 label's bad sector is replaced by the first alternate",
       !rc && filsys_label_read(fd, NULL, rd, &why) == 0 && rd->nremap == 1 &&
       rd->remap[0].bad == 2000 && rd->remap[0].len == 2 && rd->remap[0].alt == 448);
    ok("next: a rewrite keeps the dlV2 version and its bad sector",
       !rc && filsys_label_write(fd, "next", spec, &why) == 0 &&
       pread(fd, b, 4, 0) == 4 && !memcmp(b, "dlV2", 4) &&
       filsys_label_read(fd, NULL, rd, &why) == 0 && rd->nremap == 1);
    spec->start[0] = 200;
    ok("next: the front porch of a label with bad sectors does not move",
       !rc && filsys_label_write(fd, "next", spec, &why) != 0);

    memset(spec, 0, sizeof *spec);
    spec->mask = 1;
    spec->start[0] = 2;  spec->size[0] = 100;
    ok("next: a slice under the label's copies is refused",
       filsys_label_write(fd, "next", spec, &why) != 0);
    spec->start[0] = 64;
    spec->boot = boot;
    spec->bootlen = BOOT;
    ok("next: boot code with no porch to hold it is refused",
       ftruncate(fd, 0) == 0 && ftruncate(fd, 8192 * 512) == 0 &&
       filsys_label_write(fd, "next", spec, &why) != 0);
out:
    if (fd >= 0)
        close(fd);
    unlink(img);
    free(boot);
    free(spec);
    free(rd);
}

static void label_kinds_tests(void) {
    label_family_tests();
    label_3b2_defect_tests();
    label_e2e("unixpc floppy by disklabel.filsys", "test_matrix_l_upc.img", 40 * 2 * 8 * 512,
              "-t unixpc -g 40/2/8 -s 1:1t:", "-v sysvr2 -a 3b1 -B 1024",
              FILSYS_SVR2, 1);
    label_e2e("mbr", "test_matrix_l_mbr.img", 4 << 20,
              "-t mbr -s 1:63:2000 -s 2:2063:", "-v v7", FILSYS_V7, 2);
    label_e2e("vtoc", "test_matrix_l_vtoc.img", 4 << 20,
              "-t vtoc -g 128/4/16 -s 1:64:2000 -s 2:2064:",
              "-v sysvr4 -a i386 -B 1024", FILSYS_SVR4, 2);
    label_e2e("bsd211", "test_matrix_l_bsd.img", 4 << 20,
              "-t bsd211 -s 0:0:4000 -s 1:4000:", "-v bsd211", FILSYS_BSD211, 0);
    label_protect_test();
    label_next_test();
    label_next_optical_test();
    next_fastlink_test();
    label_flat_fallback_test();
    icheck_order_tests();
    real_image_detect_tests();
    comparison_fix_tests();
    linked_dir_tests();
    sysv_freelist_tests();
    mkfs_badblock_tests();
    sysv_xenix_state_tests();
    fsck_badblock_tests();
    label_remap_tests();
}

static void unixpc_tests(void) {
    unixpc_header_tests();
    unixpc_mkfs_tests();
    label_kinds_tests();
    sector_io_tests();
    unixpc_badblock_tests();
    unixpc_fs_tests();
    unixpc_floppy_tests();
    unixpc_rw_tests();
    unixpc_image_env();
}

/* A disk of zeroes is no file system: the editions say so, and promptly.
 * (An isize of 0 once set the free-inode count walking four billion inodes.) */
static void test_zero_image(void) {
    static const int eds[] = {
        FILSYS_PDP7, FILSYS_V1, FILSYS_V6, FILSYS_V7, FILSYS_V8, FILSYS_V9,
        FILSYS_V10, FILSYS_32V, FILSYS_COHERENT, FILSYS_XENIX, FILSYS_BSD29,
        FILSYS_BSD211, FILSYS_BSD41, FILSYS_SYSIII, FILSYS_SVR2, FILSYS_SVR4
    };
    char path[] = "test_matrix_zero_XXXXXX";
    int fd = mkstemp(path);
    ok("zero image: made", fd >= 0 && ftruncate(fd, 4 << 20) == 0);
    if (fd < 0)
        return;
    close(fd);
    alarm(30);
    for (size_t i = 0; i < sizeof(eds) / sizeof(eds[0]); i++) {
        filsys_t *fs = NULL;
        int rc = filsys_open(&fs, eds[i], path, 1, 0, 0, 0, NULL);
        char what[48];
        snprintf(what, sizeof(what), "zero image: edition %d refuses", eds[i]);
        /* PDP-7 has no geometry in a superblock to find wrong: it only has
         * to come back. */
        ok(what, rc != 0 || eds[i] == FILSYS_PDP7);
        if (rc == 0)
            filsys_close(fs);
    }
    alarm(0);
    unlink(path);
}

/* A volume with device nodes is still recognised: their numbers, which lie
 * where block addresses do, are not taken for blocks outside the data area. */
static void test_detect_devices(void) {
    static const int eds[] = { FILSYS_V8, FILSYS_V10 };
    const char *img = "test_matrix_devices.img";
    for (size_t i = 0; i < sizeof(eds) / sizeof(eds[0]); i++) {
        filsys_t *fs = NULL;
        int made = mkfs_image(eds[i], img, 2000, NULL) == 0 &&
                   filsys_open(&fs, eds[i], img, 0, 0, 0, 0, NULL) == 0;
        ok("detect with devices: made", made);
        if (!made)
            continue;
        /* Numbers below the first data block and above the last. */
        ok("detect with devices: mknod",
           filsys_mknod(fs, "/b", S_IFBLK | 0644, 0x0003, 0, 0) == 0 &&
           filsys_mknod(fs, "/c", S_IFCHR | 0644, 0xfffe, 0, 0) == 0);
        filsys_close(fs);
        fs = NULL;
        ok("detect with devices: still recognised",
           filsys_open(&fs, eds[i], img, 1, 0, 0, 0, NULL) == 0);
        int fd = open(img, O_RDONLY);
        filsys_detect_t det;
        const char *why = NULL;
        uint64_t size = 0;
        ok("detect with devices: detector",
           fd >= 0 && filsys_dev_size(fd, &size) == 0 &&
           filsys_detect(&det, fd, 0, size, eds[i], &why) == 0);
        if (fd >= 0)
            close(fd);
        if (fs)
            filsys_close(fs);
        unlink(img);
    }
}

/* A directory renamed over is freed at once, deferred unlinking or not: only a
 * file is kept for a holder that still has it open.  Left allocated it was a
 * directory no name reached. */
static void test_rename_over_dir_deferred(void) {
    static const int eds[] = { FILSYS_V6, FILSYS_V7, FILSYS_BSD211, FILSYS_V10 };
    const char *img = "test_matrix_redir.img";
    for (size_t i = 0; i < sizeof(eds) / sizeof(eds[0]); i++) {
        filsys_t *fs = NULL;
        int made = mkfs_image(eds[i], img, 2000, NULL) == 0 &&
                   filsys_open(&fs, eds[i], img, 0, 0, 0, 0, NULL) == 0;
        ok("rename over a directory: made", made);
        if (!made)
            continue;
        uint32_t root = filsys_rootino(fs);
        ok("rename over a directory: two made",
           filsys_mkdir(fs, "/a", 0755, 0, 0) == 0 &&
           filsys_mkdir(fs, "/b", 0755, 0, 0) == 0);
        ok("rename over a directory: renamed",
           filsys_rename_in(fs, root, "a", root, "b", 0, 1) == 0);
        ok("rename over a directory: clean", filsys_check(fs) == 0);
        filsys_close(fs);
        unlink(img);
    }
}

/* mkfs on a used disk leaves nothing of what was there in the superblock: an
 * old one's numbers, in fields mkfs does not set (V8's s_fsmnt among them),
 * made the new file system unrecognisable. */
static void test_mkfs_used_disk(void) {
    static const int eds[] = {
        FILSYS_V6, FILSYS_V7, FILSYS_32V, FILSYS_BSD41, FILSYS_BSD29, FILSYS_BSD211,
        FILSYS_V8, FILSYS_V10
    };
    const char *img = "test_matrix_used.img";
    for (size_t i = 0; i < sizeof(eds) / sizeof(eds[0]); i++) {
        filsys_desc_t desc = filsys_getformat(eds[i]);
        uint64_t size = 2000 * (uint64_t)desc.bsize;
        int fd = open(img, O_RDWR | O_CREAT | O_TRUNC, 0666);
        uint8_t junk[512];
        memset(junk, 0x0e, sizeof junk);
        int made = fd >= 0;
        for (uint64_t at = 0; made && at < size; at += sizeof junk)
            made = write(fd, junk, sizeof junk) == (ssize_t)sizeof junk;
        filsys_mkfs_opts_t opts = {0};
        opts.blocks = 2000;
        uint64_t written = 0;
        const char *err = NULL;
        made = made && filsys_mkfs(eds[i], &filsys_io_file, fd, 0, &opts,
                                   &written, &err) == 0;
        ok("mkfs on a used disk: made", made);
        uint8_t sb[512];
        /* The last 14 bytes of V8's mount name, and all around it. */
        if (made && (eds[i] == FILSYS_V8 || eds[i] == FILSYS_V10)) {
            made = pread(fd, sb, sizeof sb, (off_t)desc.bsize) == (ssize_t)sizeof sb;
            int clear = made;
            for (int k = 0; clear && k < 14; k++)
                clear = sb[230 + k] == 0;
            ok("mkfs on a used disk: no old mount name", clear);
        }
        if (fd >= 0)
            close(fd);
        filsys_t *fs = NULL;
        ok("mkfs on a used disk: clean",
           filsys_open(&fs, eds[i], img, 1, 0, 0, 0, NULL) == 0 &&
           filsys_check(fs) == 0);
        if (fs)
            filsys_close(fs);
        unlink(img);
    }
}

/* A name whose inode has been cleared: fsck -y removes the name, and the
 * volume is then clean. */
static void test_fsck_dangling_entry(void) {
    static const int eds[] = {
        FILSYS_PDP7, FILSYS_V1, FILSYS_V6, FILSYS_V7, FILSYS_32V, FILSYS_BSD211,
        FILSYS_V8, FILSYS_V10, FILSYS_UFS1
    };
    const char *img = "test_matrix_dang.img";
    for (size_t i = 0; i < sizeof eds / sizeof eds[0]; i++) {
        const char *name = filsys_getformat(eds[i]).name;
        char what[96], out[2048];
        uint32_t ino = 0, kept = 0;
        filsys_inode_t ip;
        filsys_t *fs = NULL;
        unlink(img);
        int blocks = eds[i] == FILSYS_PDP7 ? 0 : eds[i] == FILSYS_V1 ? 4000 : 8000;
        int made = mkfs_image(eds[i], img, blocks, NULL) == 0 &&
                   filsys_open(&fs, eds[i], img, 0, 0, 0, 0, NULL) == 0;
        if (made) {
            made = filsys_mkdir(fs, "/d", 0755, 0, 0) == 0 &&
                   filsys_create(fs, "/d/gone", 0644, 0, 0, NULL) == 0 &&
                   filsys_create(fs, "/d/kept", 0644, 0, 0, NULL) == 0 &&
                   filsys_lookup(fs, "/d/gone", &ino, &ip) == 0;
            filsys_close(fs);
        }
        snprintf(what, sizeof what, "%s: dangling entry: made", name);
        ok(what, made);
        if (!made)
            continue;
        run_fmt(out, sizeof out, "./fsck.filsys -v %s -C %u %s 2>&1; "
                "./fsck.filsys -v %s -f -y %s 2>&1; "
                "./fsck.filsys -v %s -n %s 2>&1; echo rc=$?",
                name, ino, img, name, img, name, img);
        snprintf(what, sizeof what, "%s: dangling entry: repaired, then clean", name);
        ok(what, strstr(out, "rc=0") != NULL);
        fs = NULL;
        snprintf(what, sizeof what, "%s: dangling entry: only that name removed", name);
        ok(what, filsys_open(&fs, eds[i], img, 1, 0, 0, 0, NULL) == 0 &&
                 filsys_lookup(fs, "/d/gone", &kept, &ip) == -ENOENT &&
                 filsys_lookup(fs, "/d/kept", &kept, &ip) == 0);
        if (fs)
            filsys_close(fs);
        unlink(img);
    }
}

/* Two files naming the same blocks: fsck -r gives the second copies of its
 * own, and the volume is then clean with both files whole. */
static void test_fsck_dups(void) {
    static const int eds[] = { FILSYS_V7, FILSYS_UFS1 };
    const char *img = "test_matrix_dups.img";
    static uint8_t data[40000], back[40000];
    for (size_t i = 0; i < sizeof data; i++)
        data[i] = (uint8_t)(i * 7 + i / 512);
    for (size_t k = 0; k < sizeof eds / sizeof eds[0]; k++) {
        const char *name = filsys_getformat(eds[k]).name;
        /* a direct block or more and, on UFS, a tail of fragments */
        size_t len = eds[k] == FILSYS_UFS1 ? 20000 : 3000;
        char what[96], out[2048];
        uint32_t a = 0, b = 0;
        filsys_inode_t ai, bi;
        filsys_t *fs = NULL;
        unlink(img);
        int made = mkfs_image(eds[k], img, 8000, NULL) == 0 &&
                   filsys_open(&fs, eds[k], img, 0, 0, 0, 0, NULL) == 0;
        if (made) {
            made = filsys_create(fs, "/a", 0644, 0, 0, NULL) == 0 &&
                   filsys_create(fs, "/b", 0644, 0, 0, NULL) == 0 &&
                   filsys_lookup(fs, "/a", &a, &ai) == 0 &&
                   filsys_lookup(fs, "/b", &b, &bi) == 0 &&
                   filsys_write_ino(fs, a, data, len, 0) == (ssize_t)len &&
                   filsys_write_ino(fs, b, data + 1000, len, 0) == (ssize_t)len;
            filsys_close(fs);
        }
        filsys_edition_t e;
        memset(&e, 0, sizeof e);
        e.desc = filsys_getformat(eds[k]);
        made = made && !filsys_fl_alloc(&e, &e.desc) &&
               e.desc.ops->open(&e, img, 0, &e.desc, 0) == 0;
        if (made) {
            made = e.desc.ops->inode->read_inode(&e, a, &ai) == 0 &&
                   e.desc.ops->inode->read_inode(&e, b, &bi) == 0;
            bi.addr[0] = ai.addr[0];
            bi.addr[1] = ai.addr[1];
            made = made && e.desc.ops->inode->write_inode(&e, b, &bi) == 0 &&
                   e.desc.ops->close(&e) == 0;
            filsys_fl_free(&e);
        }
        snprintf(what, sizeof what, "%s: duplicate blocks: made", name);
        ok(what, made);
        if (!made)
            continue;
        run_fmt(out, sizeof out, "./fsck.filsys -v %s -r %s 2>&1; "
                "./fsck.filsys -v %s -f -y %s 2>&1; "
                "./fsck.filsys -v %s -n %s 2>&1; echo rc=$?",
                name, img, name, img, name, img);
        snprintf(what, sizeof what, "%s: duplicate blocks: resolved, then clean", name);
        ok(what, strstr(out, "resolved 2/2") != NULL && strstr(out, "rc=0") != NULL);
        fs = NULL;
        int same = filsys_open(&fs, eds[k], img, 1, 0, 0, 0, NULL) == 0 &&
                   filsys_read_ino(fs, a, back, len, 0) == (ssize_t)len &&
                   !memcmp(back, data, len) &&
                   filsys_read_ino(fs, b, back, len, 0) == (ssize_t)len &&
                   !memcmp(back, data, eds[k] == FILSYS_UFS1 ? len : 1024);
        snprintf(what, sizeof what, "%s: duplicate blocks: both files read", name);
        ok(what, same);
        if (fs)
            filsys_close(fs);
        unlink(img);
    }
}

/* A UFS volume with no whole block free: a short file still grows into the
 * fragments beside it, or elsewhere, and its neighbours keep their bytes. */
/* FreeBSD refuses a volume whose CGSIZE is over its block size: the header,
 * UFS1's tables, the two maps and one word.  A small block and enough sectors
 * fill a group to the last fragment. */
static void test_ufs_cgsize(void) {
    static const struct { int edition, at, hdr; } u[] = {
        { FILSYS_UFS1, 8192, 168 + 6 + 4 }, { FILSYS_UFS2, 65536, 168 + 4 },
    };
    for (size_t i = 0; i < sizeof u / sizeof u[0]; i++) {
        const char *img = "test_matrix_cgsize.img";
        int fd = open(img, O_RDWR | O_CREAT | O_TRUNC, 0666);
        filsys_mkfs_opts_t opts = {0};
        opts.blocks = 400000;
        opts.bsize = 4096;
        uint64_t written = 0;
        const char *err = NULL;
        uint8_t sb[1536];
        int made = fd >= 0 && ftruncate(fd, 400000L * 512) == 0 &&
                   filsys_mkfs(u[i].edition, &filsys_io_file, fd, 0, &opts,
                               &written, &err) == 0 &&
                   pread(fd, sb, sizeof sb, u[i].at) == (ssize_t)sizeof sb;
        ok("ufs cgsize mkfs", made);
        if (made) {
            const byte_order_ops_t *bo = filsys_getformat(u[i].edition).bo;
            uint32_t ipg = bo->get32(sb + 184), fpg = bo->get32(sb + 188);
            ok(u[i].edition == FILSYS_UFS1 ? "ufs1 group header fits a block"
                                           : "ufs2 group header fits a block",
               u[i].hdr + (ipg + 7) / 8 + (fpg + 7) / 8 <= bo->get32(sb + 48));
        }
        if (fd >= 0)
            close(fd);
        unlink(img);
    }
}

/* The last group's cylinder count follows the flavour: 0 for the plain 4.4BSD
 * form and OpenBSD, 1 for NetBSD and FreeBSD; and findfs names the flavour
 * back from the marks mkfs left, for UFS1 and UFS2 alike. */
/* Whose volume it is decides how it is written: each system keeps its
 * fs_flags in its own place, and what its journals and check hashes would
 * make of a write that does not keep them.  A volume made for each system is
 * opened for writing with the flags of that system set, one at a time. */
static int ufs_writable_with(int ed, int flavor, int blocks, off_t sbat, int at,
                             uint32_t value, const char *img) {
    int fd = open(img, O_RDWR | O_CREAT | O_TRUNC, 0666);
    filsys_mkfs_opts_t opts = {0};
    opts.blocks = (uint64_t)blocks;
    opts.flavor = flavor;
    uint64_t written = 0;
    const char *err = NULL;
    int made = fd >= 0 && ftruncate(fd, (off_t)blocks * 512) == 0 &&
               filsys_mkfs(ed, &filsys_io_file, fd, 0, &opts, &written, &err) == 0;
    const byte_order_ops_t *bo = filsys_getformat(ed).bo;
    uint8_t w[4];
    bo->put32(w, value);
    made = made && pwrite(fd, w, 4, sbat + at) == 4;
    if (fd >= 0)
        close(fd);
    if (!made)
        return -1;
    filsys_t *fs;
    int rc = filsys_open(&fs, ed, img, 0, 0, 0, 0, NULL);
    if (rc == 0)
        filsys_close(fs);
    return rc == 0;
}

static void test_ufs_flags_by_system(void) {
    static const struct {
        int ed, flavor, at;
        uint32_t value;
        int writable;
        const char *what;
    } t[] = {
        { FILSYS_UFS2, FILSYS_FLAVOR_FREEBSD, 1312, 0x2, 1, "soft updates" },
        { FILSYS_UFS2, FILSYS_FLAVOR_FREEBSD, 1312, 0x100, 1, "NFSv4 ACLs" },
        { FILSYS_UFS2, FILSYS_FLAVOR_FREEBSD, 1312, 0x8, 0, "the soft-updates journal" },
        { FILSYS_UFS2, FILSYS_FLAVOR_FREEBSD, 1312, 0x40, 0, "gjournal" },
        { FILSYS_UFS2, FILSYS_FLAVOR_FREEBSD, 1308, 0x7, 1, "check hashes of superblock, groups and inodes (kept up)" },
        { FILSYS_UFS2, FILSYS_FLAVOR_FREEBSD, 1308, 0x1f, 0, "check hashes of directories and indirect blocks" },
        { FILSYS_UFS1, FILSYS_FLAVOR_FREEBSD, 1312, 0x2, 1, "soft updates" },
        { FILSYS_UFS1, FILSYS_FLAVOR_FREEBSD, 1312, 0x8, 0, "the soft-updates journal" },
        { FILSYS_UFS2, FILSYS_FLAVOR_NETBSD, 1312, 0x2, 1, "soft updates" },
        /* one byte at 211; from 4.5 on 1312 counts inodes being freed */
        { FILSYS_UFS1, FILSYS_FLAVOR_FREEBSD45, 211, 0x2, 1, "soft updates" },
        { FILSYS_UFS1, FILSYS_FLAVOR_FREEBSD45, 211, 0x8, 0, "an unknown flag" },
        { FILSYS_UFS1, FILSYS_FLAVOR_FREEBSD45, 1312, 0x8, 1, "inodes pending at 1312" },
        { FILSYS_UFS1, FILSYS_FLAVOR_FREEBSD22, 211, 0x2, 1, "soft updates" },
        { FILSYS_UFS1, FILSYS_FLAVOR_FREEBSD22, 211, 0x8, 0, "an unknown flag" },
        { FILSYS_UFS2, FILSYS_FLAVOR_NETBSD, 1312, 0x100, 0, "WAPBL, the log" },
        { FILSYS_UFS2, FILSYS_FLAVOR_NETBSD, 1312, 0x200, 0, "in-filesystem quotas" },
        { FILSYS_UFS1, FILSYS_FLAVOR_NETBSD, 1312, 0x100, 0, "WAPBL, the log" },
        /* OpenBSD's flags are at 1308; what is at 1312 is the time of its fsck */
        { FILSYS_UFS2, FILSYS_FLAVOR_OPENBSD, 1312, 0x5f000000, 1, "fs_fscktime" },
        { FILSYS_UFS2, FILSYS_FLAVOR_OPENBSD, 1308, 0x10, 0, "a flag it does not have" },
        { FILSYS_UFS1, FILSYS_FLAVOR_OPENBSD, 1312, 0x5f000000, 1, "fs_fscktime" },
        /* plain 4.4BSD has no flags there: anything but unclean is some other system's */
        { FILSYS_UFS1, FILSYS_FLAVOR_44BSD, 1308, 0x1, 1, "the unclean flag at 1308" },
        { FILSYS_UFS1, FILSYS_FLAVOR_44BSD, 1308, 0x8, 0, "an unknown flag at 1308" },
        { FILSYS_UFS1, FILSYS_FLAVOR_44BSD, 1312, 0x8, 1, "a count at 1312, not yet flags," },
    };
    for (size_t k = 0; k < sizeof t / sizeof t[0]; k++) {
        const char *img = "test_matrix_flags.img";
        int blocks = t[k].ed == FILSYS_UFS2 ? 70000 : 8000;
        off_t sbat = t[k].ed == FILSYS_UFS2 ? 65536 : 8192;
        int r = ufs_writable_with(t[k].ed, t[k].flavor, blocks, sbat, t[k].at,
                                  t[k].value, img);
        char what[128];
        snprintf(what, sizeof what, "%s %s volume with %s is %s",
                 t[k].ed == FILSYS_UFS2 ? "ufs2" : "ufs1", ffs_flavor_name(t[k].flavor),
                 t[k].what, t[k].writable ? "writable" : "refused for writing");
        ok(what, r == t[k].writable);
        unlink(img);
    }
}

/* OpenBSD's UFS2 flags are where FreeBSD says which check hashes it keeps:
 * whatever flags are set, the volume is OpenBSD's, and writing or repairing
 * it leaves the places of FreeBSD's hashes (superblock 1304, group 132, inode
 * 244) alone. */
static void test_ufs2_openbsd_flags_no_hashes(void) {
    static const uint32_t flags[] = { 0x01, 0x02, 0x04, 0x05, 0x07, 0x81 };
    const byte_order_ops_t *bo = filsys_getformat(FILSYS_UFS2).bo;
    for (size_t k = 0; k < sizeof flags / sizeof flags[0]; k++) {
        const char *img = "test_matrix_obsd.img";
        const off_t sbat = 65536;
        int fd = open(img, O_RDWR | O_CREAT | O_TRUNC, 0666);
        filsys_mkfs_opts_t opts = {0};
        opts.blocks = 70000;
        opts.flavor = FILSYS_FLAVOR_OPENBSD;
        uint64_t written = 0;
        const char *err = NULL;
        uint8_t w[4], sb[1536], hsb[4] = {0}, hcg[4] = {0}, a[4], b[4];
        int made = fd >= 0 && ftruncate(fd, (off_t)70000 * 512) == 0 &&
                   filsys_mkfs(FILSYS_UFS2, &filsys_io_file, fd, 0, &opts, &written, &err) == 0;
        bo->put32(w, flags[k]);
        made = made && pwrite(fd, w, 4, sbat + 1308) == 4 &&
               pread(fd, sb, sizeof sb, sbat) == (ssize_t)sizeof sb;
        off_t cg = made ? (off_t)bo->get32(sb + 12) * bo->get32(sb + 52) : 0;
        made = made && pread(fd, hsb, 4, sbat + 1304) == 4 && pread(fd, hcg, 4, cg + 132) == 4;

        char what[160], out[1024] = "";
        const char *const find[] = { "./findfs.filsys", "-V", img, NULL };
        if (made)
            run_argv(find, out, sizeof out);
        snprintf(what, sizeof what, "ufs2 -T openbsd with flags 0x%x is judged OpenBSD", flags[k]);
        ok(what, made && strstr(out, "made by: OpenBSD") != NULL && !strstr(out, "fs_metackhash"));

        /* written by the engine where the flags allow it, else by fsck */
        uint32_t ino = 0;
        filsys_t *fs = NULL;
        int wrote = 0;
        if (made && filsys_open(&fs, FILSYS_UFS2, img, 0, 0, 0, 0, NULL) == 0) {
            wrote = filsys_mkdir(fs, "/d", 0755, 0, 0) == 0 && filsys_walk(fs, 2, "d", &ino) == 0;
            filsys_close(fs);
        }
        if (made && (flags[k] & 0x04)) {
            const char *const fsck[] = { "./fsck.filsys", "-f", "-y", "-v", "ufs2", img, NULL };
            ok("ufs2 -T openbsd: fsck.filsys runs to the end", run_argv(fsck, out, sizeof out) >= 0);
        }
        int same = made && pread(fd, a, 4, sbat + 1304) == 4 && pread(fd, b, 4, cg + 132) == 4 &&
                   !memcmp(a, hsb, 4) && !memcmp(b, hcg, 4);
        if (same && wrote) {
            uint32_t ipg = bo->get32(sb + 184), fpg = bo->get32(sb + 188), inopb = bo->get32(sb + 120);
            off_t fsba = (off_t)(ino / ipg) * fpg + bo->get32(sb + 16) +
                         (off_t)((ino % ipg) / inopb) * bo->get32(sb + 56);
            off_t at = fsba * bo->get32(sb + 52) + (off_t)(ino % inopb) * 256 + 244;
            same = pread(fd, a, 4, at) == 4 && !a[0] && !a[1] && !a[2] && !a[3];
        }
        snprintf(what, sizeof what, "ufs2 -T openbsd with flags 0x%x: no check hash is written%s",
                 flags[k], wrote ? "" : " (not opened for writing)");
        ok(what, same && (wrote || (flags[k] & 0x06)));
        if (fd >= 0)
            close(fd);
        unlink(img);
    }
}

/* OpenBSD's fsck_ffs works the size of a cylinder group out from the
 * superblock (CGSIZE, sys/ufs/ffs/fs.h) and refuses any other: its struct cg is
 * 168 bytes, then a word, the old tables by cylinder (fs_cpg, fs_nrpos) and
 * the two maps.  At a small fragment size a few bytes left out show. */
static void test_ufs_openbsd_cgsize(void) {
    static const uint32_t bsizes[] = { 4096, 8192, 32768, 65536 };
    static const int volumes[] = { 70000, 400000 };
    for (int ed = 0; ed < 2; ed++) {
        const int edition = ed ? FILSYS_UFS2 : FILSYS_UFS1;
        const off_t sbat = ed ? 65536 : 8192;
        const byte_order_ops_t *bo = filsys_getformat(edition).bo;
        for (size_t b = 0; b < sizeof bsizes / sizeof bsizes[0]; b++)
            for (size_t v = 0; v < sizeof volumes / sizeof volumes[0]; v++) {
                const char *img = "test_matrix_cgsize.img";
                int fd = open(img, O_RDWR | O_CREAT | O_TRUNC, 0666);
                filsys_mkfs_opts_t opts = {0};
                opts.blocks = (uint64_t)volumes[v];
                opts.bsize = bsizes[b];
                opts.flavor = FILSYS_FLAVOR_OPENBSD;
                uint64_t written = 0;
                const char *err = NULL;
                uint8_t sb[1536];
                int made = fd >= 0 && ftruncate(fd, (off_t)volumes[v] * 512) == 0 &&
                           filsys_mkfs(edition, &filsys_io_file, fd, 0, &opts, &written, &err) == 0 &&
                           pread(fd, sb, sizeof sb, sbat) == (ssize_t)sizeof sb;
                uint32_t want = 0, have = 0;
                if (made) {
                    uint32_t fsize = bo->get32(sb + 52), cpg = bo->get32(sb + 180);
                    want = 168 + 4 + cpg * 4 + cpg * bo->get32(sb + 1360) * 2 +
                           (bo->get32(sb + 184) + 7) / 8 + (bo->get32(sb + 188) + 7) / 8;
                    want = (want + fsize - 1) / fsize * fsize;
                    have = bo->get32(sb + 160);
                }
                char what[160];
                snprintf(what, sizeof what,
                         "%s -T openbsd -B %u, %d sectors: group size %u is fsck_ffs's %u",
                         ed ? "ufs2" : "ufs1", bsizes[b], volumes[v], have, want);
                ok(what, made && have == want && have <= bsizes[b]);
                if (fd >= 0)
                    close(fd);
                unlink(img);
            }
    }
}

/* The check hashes of a FreeBSD UFS2 volume: there as mkfs makes it and after
 * writing; fsck.filsys finds a wrong one in the superblock, a group or an
 * inode, and -y rewrites it; without FreeBSD's flag they are stale and are not
 * looked at. */
static int hashes_said(const char *img, const char *mode, int *wrong) {
    char out[4096];
    const char *const argv[] = { "./fsck.filsys", "-f", mode, "-v", "ufs2", img, NULL };
    int rc = run_argv(argv, out, sizeof out);
    *wrong = 0;
    for (const char *q = out; (q = strstr(q, "check hash wrong")) != NULL; q++)
        (*wrong)++;
    return rc < 0 ? 0 : strstr(out, "errors=0") != NULL;
}

static void test_ufs2_check_hashes(void) {
    const char *img = "test_matrix_hash.img";
    const byte_order_ops_t *bo = filsys_getformat(FILSYS_UFS2).bo;
    int fd = open(img, O_RDWR | O_CREAT | O_TRUNC, 0666);
    filsys_mkfs_opts_t opts = {0};
    opts.blocks = 70000;
    opts.flavor = FILSYS_FLAVOR_FREEBSD;
    uint64_t written = 0;
    const char *err = NULL;
    uint8_t sb[1536], junk[65536];
    memset(junk, 0xa5, sizeof junk);    /* a disk that held something else */
    int made = fd >= 0 && ftruncate(fd, (off_t)70000 * 512) == 0;
    for (off_t o = 0; made && o + (off_t)sizeof junk <= (off_t)70000 * 512; o += sizeof junk)
        made = pwrite(fd, junk, sizeof junk, o) == (ssize_t)sizeof junk;
    made = made && filsys_mkfs(FILSYS_UFS2, &filsys_io_file, fd, 0, &opts, &written, &err) == 0 &&
               pread(fd, sb, sizeof sb, 65536) == (ssize_t)sizeof sb;
    ok("ufs2 -T freebsd: hashes of superblock, groups and inodes, with their flag",
       made && bo->get32(sb + 1308) == 7 && (bo->get32(sb + 1312) & 0x200) &&
       bo->get32(sb + 992 + (bo == &bo_be ? 4 : 0)) == 65536);
    int wrong = -1;
    int clean = made && hashes_said(img, "-n", &wrong);
    ok("ufs2 -T freebsd: a new volume's hashes are right", clean && wrong == 0);

    int copies = made;
    for (uint32_t cg = 0; copies && cg < bo->get32(sb + 44); cg++) {
        uint8_t c[8192];
        uint32_t n = bo->get32(sb + 104);
        off_t at = ((off_t)cg * bo->get32(sb + 188) + bo->get32(sb + 8)) * bo->get32(sb + 52);
        copies = n <= sizeof c && pread(fd, c, n, at) == (ssize_t)n;
        if (!copies)
            break;
        uint32_t was = bo->get32(c + 1304);
        bo->put32(c + 1304, 0);
        copies = was == ffs_crc32c(~(uint32_t)0, c, n) &&
                 bo->get32(c + 992 + (bo == &bo_be ? 4 : 0)) == (uint32_t)at;
    }
    ok("ufs2 -T freebsd: each superblock copy has its place and its hash", copies);

    filsys_t *fs = NULL;
    int wrote = 0;
    if (made && filsys_open(&fs, FILSYS_UFS2, img, 0, 0, 0, 0, NULL) == 0) {
        wrote = filsys_mkdir(fs, "/d", 0755, 0, 0) == 0 &&
                filsys_create(fs, "/d/f", 0644, 0, 0, NULL) == 0 &&
                filsys_write(fs, "/d/f", sb, sizeof sb, 0) == (int)sizeof sb;
        filsys_close(fs);
    }
    wrong = -1;
    clean = wrote && hashes_said(img, "-n", &wrong);
    ok("ufs2 -T freebsd: hashes right after writing", clean && wrong == 0);

    /* one byte of each kind of hash */
    off_t at[3] = { 65536 + 1304, 0, 0 };
    if (made) {
        off_t fsize = bo->get32(sb + 52);
        at[1] = bo->get32(sb + 12) * fsize + 132;
        at[2] = bo->get32(sb + 16) * fsize + 2 * 256 + 244;
    }
    int broke = made;
    for (int i = 0; broke && i < 3; i++) {
        uint8_t c;
        broke = pread(fd, &c, 1, at[i]) == 1;
        c ^= 0x55;
        broke = broke && pwrite(fd, &c, 1, at[i]) == 1;
    }
    wrong = -1;
    clean = broke && hashes_said(img, "-n", &wrong);
    ok("ufs2 -T freebsd: fsck -n finds the three wrong hashes and changes nothing",
       broke && !clean && wrong == 3);
    wrong = -1;
    if (broke)
        hashes_said(img, "-y", &wrong);
    ok("ufs2 -T freebsd: fsck -y is told of the three", wrong == 3);
    wrong = -1;
    clean = broke && hashes_said(img, "-n", &wrong);
    ok("ufs2 -T freebsd: and has rewritten them", clean && wrong == 0);

    /* FreeBSD's flag cleared (an older kernel had it): the hashes are stale */
    uint8_t zero[4] = {0}, c = 0x5a;
    int stale = made && pwrite(fd, zero, 4, 65536 + 1312) == 4 && pwrite(fd, &c, 1, at[1]) == 1;
    wrong = -1;
    clean = stale && hashes_said(img, "-n", &wrong);
    ok("ufs2: without the flag, stale hashes are not faults", clean && wrong == 0);
    if (fd >= 0)
        close(fd);
    unlink(img);
}

/* What newfs leaves in the root, told only where it is there.  On a UFS1 volume
 * the other tells of the NetBSD and OpenBSD flavours leave several systems, so
 * the verdict moves with these; on UFS2 the tell is looked for by name. */
static int findfs_says(const char *img, const char *what) {
    char out[4096];
    const char *const argv[] = { "./findfs.filsys", "-V", img, NULL };
    return run_argv(argv, out, sizeof out) == 0 && strstr(out, what) != NULL;
}

/* A Solaris log in a volume of byte order `bo`: four blocks taken from a
 * file, which keeps none of them, the first holding the extents that name the
 * other three, and fs_logbno naming the first.  fs_logbno lies where 4.4BSD
 * has fs_inodefmt, so the volume is restated in Solaris's 4.2BSD form: the
 * root's names lose their types.  Returns 0 if it could not be laid out. */
static int solaris_log(const char *img, const byte_order_ops_t *bo) {
    uint8_t *sb = malloc(2048), *b = NULL, ino_raw[128];
    filsys_t *fs = NULL;
    uint32_t ino = 0;
    int fd = open(img, O_RDWR);
    int made = sb && fd >= 0 && pread(fd, sb, 2048, 8192) == 2048;
    uint32_t bsize = made ? bo->get32(sb + 48) : 0, fsize = made ? bo->get32(sb + 52) : 0;
    uint32_t shift = made ? bo->get32(sb + 100) : 0;
    made = made && bsize && fsize && shift < 8 && (b = calloc(1, bsize)) != NULL &&
           filsys_open(&fs, FILSYS_UFS1, img, 0, 0, 0, 0, NULL) == 0 &&
           filsys_create(fs, "/log", 0100600, 0, 0, &ino) == 0;
    for (uint32_t i = 0; made && i < 4; i++)
        made = filsys_write(fs, "/log", b, bsize, (off_t)i * bsize) == (ssize_t)bsize;
    if (fs)
        filsys_close(fs);
    off_t itab = made ? (off_t)bo->get32(sb + 16) * fsize : 0;
    uint8_t w[4] = {0};
    made = made && pread(fd, w, 4, itab + 2 * 128 + 40) == 4;
    off_t dir = made ? (off_t)bo->get32(w) * fsize : 0;
    made = made && pread(fd, b, 512, dir) == 512;
    for (size_t e = 0, len = 0; made && e + 8 < 512; e += len) {
        uint8_t namlen = b[e + 7];             /* after d_type */
        b[e + 6] = bo == &bo_le ? namlen : 0;  /* a 16-bit d_namlen */
        b[e + 7] = bo == &bo_le ? 0 : namlen;
        len = bo->get16(b + e + 4);
        made = len >= 8;
    }
    uint8_t none[4] = {0};
    made = made && pwrite(fd, b, 512, dir) == 512 &&
           pwrite(fd, none, 4, 8192 + 1320) == 4;   /* fs_maxsymlinklen */
    if (made)
        memset(b, 0, bsize);
    off_t at = itab + (off_t)ino * 128;
    made = made && pread(fd, ino_raw, 128, at) == 128;
    if (made) {
        uint32_t db[4];
        for (int i = 0; i < 4; i++)
            db[i] = bo->get32(ino_raw + 40 + 4 * i);
        memset(ino_raw + 8, 0, 8);             /* di_size */
        memset(ino_raw + 40, 0, 16);           /* di_db */
        memset(ino_raw + 104, 0, 4);           /* di_blocks */
        bo->put32(b + 8, 3);                   /* type 0, three extents */
        bo->put32(b + 12, 3 * bsize);
        for (uint32_t i = 0; i < 3; i++) {
            bo->put32(b + 20 + 12 * i, i * (bsize / 512));
            bo->put32(b + 24 + 12 * i, db[i + 1] << shift);
            bo->put32(b + 28 + 12 * i, bsize / 512);
        }
        uint32_t sum = 0;
        for (uint32_t i = 0; i < bsize; i += 4)
            sum += bo->get32(b + i);
        bo->put32(b + 4, sum);
        uint8_t l[4];
        bo->put32(l, db[0] << shift);
        made = pwrite(fd, ino_raw, 128, at) == 128 &&
               pwrite(fd, b, bsize, (off_t)db[0] * fsize) == (ssize_t)bsize &&
               pwrite(fd, l, 4, 8192 + 1324) == 4;
    }
    if (fd >= 0)
        close(fd);
    free(b);
    free(sb);
    return made;
}

/* What `fsck.filsys -n` says of a Solaris volume, which no other run opens. */
static int solaris_check_says(const char *img, const char *what) {
    char cmd[256];
    snprintf(cmd, sizeof cmd, "./fsck.filsys -n -v ufs1 %s", img);
    return strstr(tool_says(cmd), what) != NULL;
}

/* A UFS1 volume with Solaris's fs_state beside fs_time, in either byte order:
 * findfs names it, offers it read-only, and nothing opens it for writing; the
 * check counts its log's blocks as used. */
static void test_ufs_solaris(void) {
    const char *img = "test_matrix_solaris.img";
    for (int be = 0; be <= 1; be++) {
        int fd = open(img, O_RDWR | O_CREAT | O_TRUNC, 0666);
        filsys_mkfs_opts_t opts = {0};
        opts.blocks = 70000;
        opts.arch = be ? "sparc" : "x86";
        uint64_t written = 0;
        const char *err = NULL;
        int made = fd >= 0 && ftruncate(fd, (off_t)70000 * 512) == 0 &&
                   filsys_mkfs(FILSYS_UFS1, &filsys_io_file, fd, 0, &opts, &written, &err) == 0;
        /* fs_time at 32; fs_state at 132, or 1336 in the big-endian layout */
        uint8_t t[4], s[4];
        made = made && pread(fd, t, 4, 8192 + 32) == 4;
        const byte_order_ops_t *bo = be ? &bo_be : &bo_le;
        if (made) {
            bo->put32(s, 0x7c269d38u - bo->get32(t));
            made = pwrite(fd, s, 4, 8192 + (be ? 1336 : 132)) == 4;
        }
        if (fd >= 0)
            close(fd);
        filsys_t *fs = NULL;
        int refused = made && filsys_open(&fs, FILSYS_UFS1, img, 0, 0, 0, 0, NULL) != 0;
        if (made && !refused)
            filsys_close(fs);
        fs = NULL;
        int reads = made && filsys_open(&fs, FILSYS_UFS1, img, 1, 0, 0, 0, NULL) == 0;
        if (reads)
            filsys_close(fs);
        char what[96];
        snprintf(what, sizeof what, "Solaris volume (%s): not opened for writing", opts.arch);
        ok(what, refused);
        snprintf(what, sizeof what, "Solaris volume (%s): read", opts.arch);
        ok(what, reads);
        snprintf(what, sizeof what, "Solaris volume (%s): findfs offers it read-only", opts.arch);
        ok(what, made && findfs_says(img, "(Solaris form, read-only)") &&
           findfs_says(img, "-o ro,offset=0"));

        /* fs_time moves when a file is written: the state goes with it */
        uint8_t none[4] = {0};
        fd = made ? open(img, O_RDWR) : -1;
        int logged = fd >= 0 && pwrite(fd, none, 4, 8192 + (be ? 1336 : 132)) == 4 &&
                     solaris_log(img, bo) && pread(fd, t, 4, 8192 + 32) == 4;
        if (logged) {
            bo->put32(s, 0x7c269d38u - bo->get32(t));
            logged = pwrite(fd, s, 4, 8192 + (be ? 1336 : 132)) == 4;
        }
        snprintf(what, sizeof what, "Solaris volume (%s): the log is not missing blocks",
                 opts.arch);
        ok(what, logged && solaris_check_says(img, "missing=0  dup=0") &&
           solaris_check_says(img, "errors=0"));
        /* without fs_logbno, and with a spoiled checksum, they are */
        uint8_t l[4] = {0}, keep[4];
        logged = logged && pread(fd, keep, 4, 8192 + 1324) == 4 &&
                 pwrite(fd, l, 4, 8192 + 1324) == 4;
        snprintf(what, sizeof what, "Solaris volume (%s): unnamed, they are missing", opts.arch);
        ok(what, logged && solaris_check_says(img, "missing=32  dup=0"));
        off_t head = logged ? (off_t)(bo->get32(keep) / 2) * 1024 : 0;
        logged = logged && pwrite(fd, keep, 4, 8192 + 1324) == 4 &&
                 pwrite(fd, "x", 1, head + 100) == 1;
        snprintf(what, sizeof what, "Solaris volume (%s): a damaged extent block is not believed",
                 opts.arch);
        ok(what, logged && solaris_check_says(img, "block of extents is not one") &&
           solaris_check_says(img, "missing=32  dup=0"));
        if (fd >= 0)
            close(fd);
    }
    unlink(img);
}

/* A device node `word` in a new UFS volume of newfs `flavor`, read back as
 * `major` and `minor`.  With `solaris` set the volume is then stamped as
 * Solaris's, which keeps the word in di_db[1] on a little-endian machine. */
static int devnum_reads(const char *flavor, const char *arch, int solaris,
                        uint32_t word, uint32_t major, uint32_t minor) {
    const char *img = "test_matrix_devnum.img";
    /* A new NetBSD UFS1 volume is FreeBSD's too, as far as anything in it
     * tells; a UFS2 one is NetBSD's. */
    int u2 = !solaris && !strcmp(flavor, "netbsd") && word > 0xffff;
    int edition = u2 ? FILSYS_UFS2 : FILSYS_UFS1;
    const char *mk[] = { "./mkfs.filsys", "-v", u2 ? "ufs2" : "ufs1", "-T", flavor,
                         "-a", arch, img, "8000", NULL };
    char *said = malloc(1024);
    uint8_t *sb = malloc(2048), w[8] = {0};
    const byte_order_ops_t *bo = strcmp(arch, "sparc") ? &bo_le : &bo_be;
    filsys_t *fs = NULL;
    uint32_t ino = 0;
    unlink(img);
    int made = said && sb && run_argv(mk, said, 1024) == 0 &&
               filsys_open(&fs, edition, img, 0, 0, 0, 0, NULL) == 0 &&
               filsys_mknod(fs, "/n", 0020600, word, 0, 0) == 0 &&
               filsys_lookup(fs, "/n", &ino, NULL) == 0;
    if (fs)
        filsys_close(fs);
    int fd = made && solaris ? open(img, O_RDWR) : -1;
    if (made && solaris) {
        made = fd >= 0 && pread(fd, sb, 2048, 8192) == 2048;
        off_t at = made ? (off_t)bo->get32(sb + 16) * bo->get32(sb + 52) +
                          (off_t)ino * 128 + 40 : 0;
        bo->put32(w + (bo == &bo_le ? 4 : 0), word);
        made = made && pwrite(fd, w, 8, at) == 8;
        bo->put32(w, 0x7c269d38u - bo->get32(sb + 32));
        made = made && pwrite(fd, w, 4, 8192 + (bo == &bo_le ? 132 : 1336)) == 4;
    }
    if (fd >= 0)
        close(fd);
    fs = NULL;
    filsys_stat_t st = {0};
    made = made && filsys_open(&fs, edition, img, 1, 0, 0, 0, NULL) == 0 &&
           filsys_stat_ino(fs, ino, &st) == 0;
    if (fs)
        filsys_close(fs);
    free(said);
    free(sb);
    unlink(img);
    return made && st.rdev_major == major && st.rdev_minor == minor;
}

/* Every system takes its device words apart its own way past a byte each. */
static void test_devnum(void) {
    static const char *const flavor[] = { "openbsd", "netbsd", "freebsd", "44bsd" };
    for (size_t i = 0; i < sizeof flavor / sizeof flavor[0]; i++) {
        char what[96];
        snprintf(what, sizeof what, "device 3,7 on a %s volume", flavor[i]);
        ok(what, devnum_reads(flavor[i], "x86", 0, 0x0307, 3, 7));
    }
    /* one word, three readings */
    ok("device word 0x00120334, OpenBSD: 3,0x1234",
       devnum_reads("openbsd", "x86", 0, 0x00120334, 3, 0x1234));
    ok("device word 0x00120334, FreeBSD: 3,0x120034",
       devnum_reads("freebsd", "x86", 0, 0x00120334, 3, 0x120034));
    ok("device word 0x00120334, NetBSD: 515,0x134",
       devnum_reads("netbsd", "x86", 0, 0x00120334, 0x203, 0x134));
    ok("device word 0x01210334, NetBSD: 259,0x1234",
       devnum_reads("netbsd", "sparc", 0, 0x01210334, 259, 0x1234));
    for (int be = 0; be <= 1; be++) {
        const char *arch = be ? "sparc" : "x86";
        char what[96];
        snprintf(what, sizeof what, "Solaris %s device, SVR3 form: 3,7", arch);
        ok(what, devnum_reads("44bsd", arch, 1, 0x0307, 3, 7));
        snprintf(what, sizeof what, "Solaris %s device, large form: 5,0x1234", arch);
        ok(what, devnum_reads("44bsd", arch, 1, (5u << 18) | 0x1234, 5, 0x1234));
    }
}

static void test_ufs_root_tells(void) {
    const char *img = "test_matrix_root.img";
    for (int v = 1; v <= 2; v++) {
        const int id = v == 1 ? FILSYS_UFS1 : FILSYS_UFS2;
        const byte_order_ops_t *bo = filsys_getformat(id).bo;
        for (int gid = 0; gid <= 5; gid += 5) {
            int fd = open(img, O_RDWR | O_CREAT | O_TRUNC, 0666);
            filsys_mkfs_opts_t opts = {0};
            opts.blocks = 70000;
            opts.flavor = FILSYS_FLAVOR_NETBSD;
            uint64_t written = 0;
            const char *err = NULL;
            filsys_t *fs = NULL;
            int made = fd >= 0 && ftruncate(fd, (off_t)70000 * 512) == 0 &&
                       filsys_mkfs(id, &filsys_io_file, fd, 0, &opts, &written, &err) == 0;
            if (made && filsys_open(&fs, id, img, 0, 0, 0, 0, NULL) == 0) {
                made = filsys_mkdir(fs, "/.snap", 0775, 0, gid) == 0;
                filsys_close(fs);
            }
            char what[96];
            snprintf(what, sizeof what, "ufs%d: a .snap directory of group %d %s FreeBSD's",
                     v, gid, gid ? "is" : "is not");
            ok(what, made &&
               findfs_says(img, "a .snap directory of group operator") == (gid == 5) &&
               (v == 2 || !gid || findfs_says(img, "4.4BSD form, FreeBSD")));
            if (fd >= 0)
                close(fd);
        }
        /* the root's times: all gone tells on UFS1 only, and one left does not */
        for (int left = 0; left <= 1; left++) {
            int fd = open(img, O_RDWR | O_CREAT | O_TRUNC, 0666);
            filsys_mkfs_opts_t opts = {0};
            opts.blocks = 70000;
            opts.flavor = FILSYS_FLAVOR_OPENBSD;
            uint64_t written = 0;
            const char *err = NULL;
            uint8_t sb[1536], zero[48] = {0};
            int made = fd >= 0 && ftruncate(fd, (off_t)70000 * 512) == 0 &&
                       filsys_mkfs(id, &filsys_io_file, fd, 0, &opts, &written, &err) == 0 &&
                       pread(fd, sb, sizeof sb, v == 1 ? 8192 : 65536) == (ssize_t)sizeof sb;
            if (made) {
                off_t root = (off_t)bo->get32(sb + 16) * bo->get32(sb + 52) +
                             2 * (v == 1 ? 128 : 256);
                size_t n = v == 1 ? (left ? 16 : 24) : (left ? 16 : 24);
                made = pwrite(fd, zero, n, root + (v == 1 ? 16 : 32)) == (ssize_t)n;
                if (made && v == 2)     /* the nanoseconds and birth time too */
                    made = pwrite(fd, zero, 12, root + 64) == 12;
            }
            char what[96];
            snprintf(what, sizeof what, "ufs%d: a root with %s %s NetBSD's", v,
                     left ? "one time left" : "no times", v == 1 && !left ? "is" : "is not");
            ok(what, made &&
               findfs_says(img, "no times on the root directory") == (v == 1 && !left) &&
               (v == 2 || findfs_says(img, "4.4BSD form, NetBSD") == (!left)));
            if (fd >= 0)
                close(fd);
        }
    }
    unlink(img);
}

/* Every tell of every system, as the table in tools/judge/TELLS lists them:
 * a volume made for a system, and then given one mark of another, is named
 * for the system the most tells agree on, and the tells' disagreement shows. */
static void test_ufs_tells(void) {
    static const struct { int ed, flavor, blocks; off_t sbat; } v[] = {
        { FILSYS_UFS1, FILSYS_FLAVOR_44BSD,   8000,  8192 },
        { FILSYS_UFS1, FILSYS_FLAVOR_OPENBSD, 8000,  8192 },
        { FILSYS_UFS1, FILSYS_FLAVOR_NETBSD,  8000,  8192 },
        { FILSYS_UFS1, FILSYS_FLAVOR_FREEBSD, 8000,  8192 },
        { FILSYS_UFS1, FILSYS_FLAVOR_FREEBSD22, 8000, 8192 },
        { FILSYS_UFS1, FILSYS_FLAVOR_FREEBSD45, 8000, 8192 },
        { FILSYS_UFS2, FILSYS_FLAVOR_OPENBSD, 70000, 65536 },
        { FILSYS_UFS2, FILSYS_FLAVOR_NETBSD,  70000, 65536 },
        { FILSYS_UFS2, FILSYS_FLAVOR_FREEBSD, 70000, 65536 },
    };
    for (size_t k = 0; k < sizeof v / sizeof v[0]; k++) {
        const char *img = "test_matrix_tells.img";
        int fd = open(img, O_RDWR | O_CREAT | O_TRUNC, 0666);
        filsys_mkfs_opts_t opts = {0};
        opts.blocks = (uint64_t)v[k].blocks;
        opts.flavor = v[k].flavor;
        uint64_t written = 0;
        const char *err = NULL;
        int made = fd >= 0 && ftruncate(fd, (off_t)v[k].blocks * 512) == 0 &&
                   filsys_mkfs(v[k].ed, &filsys_io_file, fd, 0, &opts, &written, &err) == 0;
        const byte_order_ops_t *bo = filsys_getformat(v[k].ed).bo;
        char what[128], cmd[160];
        const char *out = "";
        snprintf(cmd, sizeof cmd, "./findfs.filsys -V %s", img);
        if (made)
            out = tool_says(cmd);
        /* NetBSD's UFS1 newfs leaves nothing FreeBSD's could not have: the parent */
        const char *name = ffs_flavor_name(
            v[k].ed == FILSYS_UFS1 && v[k].flavor == FILSYS_FLAVOR_NETBSD ?
                FILSYS_FLAVOR_FREEBSD : v[k].flavor);
        char want[48];
        snprintf(want, sizeof want, "made by: %s", name);
        snprintf(what, sizeof what, "%s -T %s: the tells say %s",
                 v[k].ed == FILSYS_UFS2 ? "ufs2" : "ufs1", name, name);
        const char *at = strstr(out, want);
        /* the whole name: "FreeBSD" is also how "FreeBSD 4.5" begins */
        ok(what, made && at && (at[strlen(want)] == ':' || !strncmp(at + strlen(want), " (", 2)));
        /* FreeBSD 4.5 mounting a 2.2 volume fills in the directory averages */
        if (made && v[k].flavor == FILSYS_FLAVOR_FREEBSD22) {
            uint8_t a1[4], a2[4];
            bo->put32(a1, 16384);
            bo->put32(a2, 64);
            made = pwrite(fd, a1, 4, v[k].sbat + 1196) == 4 &&
                   pwrite(fd, a2, 4, v[k].sbat + 1200) == 4;
            out = tool_says(cmd);
            ok("ufs1 -T FreeBSD 2.2 with directory averages is FreeBSD 4.5",
               made && strstr(out, "made by: FreeBSD 4.5") != NULL);
            bo->put32(a1, 0);
            made = made && pwrite(fd, a1, 4, v[k].sbat + 1196) == 4 &&
                   pwrite(fd, a1, 4, v[k].sbat + 1200) == 4;
        }
        /* a mark of a system that does not write the others': FreeBSD's mount
         * time on a volume of another, which is then a disagreement of tells */
        if (made && v[k].flavor != FILSYS_FLAVOR_FREEBSD && v[k].ed == FILSYS_UFS1 &&
            v[k].flavor != FILSYS_FLAVOR_44BSD) {
            uint8_t w[4];
            bo->put32(w, 1700000000u);
            made = pwrite(fd, w, 4, v[k].sbat + 1208) == 4;
            out = tool_says(cmd);
            snprintf(what, sizeof what, "ufs1 -T %s with FreeBSD's mount time: tells disagree",
                     name);
            ok(what, made && strstr(out, "fs_mtime") != NULL);
        }
        /* mounted by OpenBSD: the marks its kernel adds are FreeBSD's and
         * NetBSD's too, and only its volume has no clusters */
        if (made && v[k].flavor == FILSYS_FLAVOR_OPENBSD && v[k].ed == FILSYS_UFS1) {
            uint8_t w[4], flags = 0x80;
            bo->put32(w, 0);
            made = pwrite(fd, w, 4, v[k].sbat + 1208) == 4;
            made = made && pread(fd, w, 4, v[k].sbat + 48) == 4 &&
                   pwrite(fd, w, 4, v[k].sbat + 860) == 4 &&
                   pwrite(fd, &flags, 1, v[k].sbat + 211) == 1;
            out = tool_says(cmd);
            ok("ufs1 mounted by OpenBSD: no clusters says so without doubt",
               made && strstr(out, "made by: OpenBSD:") != NULL);
        }
        if (fd >= 0)
            close(fd);
        unlink(img);
    }
}

/* The cluster length each system's newfs sets, in the default 16K blocks:
 * DragonFly 6.4.2's own root volume carries the freebsd45 pair, 7 and 7. */
static void test_ufs_clusters(void) {
    static const struct { int flavor; uint32_t maxcontig, contig; } v[] = {
        { FILSYS_FLAVOR_44BSD, 4, 4 },     { FILSYS_FLAVOR_OPENBSD, 1, 0 },
        { FILSYS_FLAVOR_NETBSD, 4, 4 },    { FILSYS_FLAVOR_FREEBSD, 64, 16 },
        { FILSYS_FLAVOR_FREEBSD22, 3, 3 }, { FILSYS_FLAVOR_FREEBSD45, 7, 7 },
    };
    const byte_order_ops_t *bo = filsys_getformat(FILSYS_UFS1).bo;
    for (size_t k = 0; k < sizeof v / sizeof v[0]; k++) {
        const char *img = "test_matrix_clusters.img";
        int fd = open(img, O_RDWR | O_CREAT | O_TRUNC, 0666);
        filsys_mkfs_opts_t opts = {0};
        opts.blocks = 40000;
        opts.flavor = v[k].flavor;
        opts.bsize = 16384;
        uint64_t written = 0;
        const char *err = NULL;
        int made = fd >= 0 && ftruncate(fd, (off_t)40000 * 512) == 0 &&
                   filsys_mkfs(FILSYS_UFS1, &filsys_io_file, fd, 0, &opts, &written, &err) == 0;
        uint8_t a[4], b[4], where[4], fsz[4], n[4];
        made = made && pread(fd, a, 4, 8192 + 88) == 4 && pread(fd, b, 4, 8192 + 1316) == 4 &&
               pread(fd, where, 4, 8192 + 12) == 4 && pread(fd, fsz, 4, 8192 + 52) == 4 &&
               pread(fd, n, 4, (off_t)bo->get32(where) * bo->get32(fsz) + 112) == 4;
        char what[128];
        snprintf(what, sizeof what, "ufs1 %s: cluster length %u, summary %u",
                 ffs_flavor_name(v[k].flavor), v[k].maxcontig, v[k].contig);
        ok(what, made && bo->get32(a) == v[k].maxcontig && bo->get32(b) == v[k].contig &&
                 (bo->get32(n) != 0) == (v[k].contig != 0));
        char out[4096];
        const char *const argv[] = { "./findfs.filsys", "-V", img, NULL };
        const char *line = made && run_argv(argv, out, sizeof out) == 0
                           ? strstr(out, "made by: ") : NULL;
        const char *end = line ? strchr(line, 10) : NULL;
        snprintf(what, sizeof what, "ufs1 %s: the tells are printed whole",
                 ffs_flavor_name(v[k].flavor));
        ok(what, end && end[-1] == 0x5d);
        if (fd >= 0)
            close(fd);
        unlink(img);
    }
}

/* The groups mkfs gives a volume are its system's newfs's.  The figures are from volumes the systems' own newfs made (64 MB, 8K blocks:
 * NetBSD 11's 3968 inodes a group where OpenBSD's form has 4096). */
static void test_ufs_group_layout(void) {
    static const struct { int ufs2, rule; uint32_t bsize, total, iblkno, contig, fpg, ipg, ncg; } v[] = {
        { 0, FFS_BY_NETBSD, 8192, 65536, 24, 8, 16384, 3968, 4 },
        { 1, FFS_BY_NETBSD, 8192, 65536, 88, 8, 16384, 3872, 4 },
    };
    for (size_t k = 0; k < sizeof v / sizeof v[0]; k++) {
        ffs_shape sh = { v[k].bsize, v[k].bsize / 8, 8, v[k].iblkno, v[k].contig,
                         v[k].ufs2 ? 256u : 128u, v[k].ufs2 };
        ffs_groups g;
        char what[96];
        snprintf(what, sizeof what, "ufs%d: NetBSD's groups for %u fragments",
                 v[k].ufs2 + 1, (unsigned)v[k].total);
        ok(what, ffs_group_layout(&sh, v[k].total, v[k].rule, &g) == 0 &&
                 g.fpg == v[k].fpg && g.ipg == v[k].ipg && g.ncg == v[k].ncg);
        sh.fsize = 0;
        ok("a shape that is absurd is refused",
           ffs_group_layout(&sh, v[k].total, v[k].rule, &g) != 0);
    }
}

/* What the walk of the tree finds: directories made on a FreeBSD volume keep
 * their depth, and no other system's do. */
static void test_ufs_walk(void) {
    const char *img = "test_matrix_walk.img";
    for (int v = 1; v <= 2; v++) {
        const int id = v == 1 ? FILSYS_UFS1 : FILSYS_UFS2;
        for (int fb = 0; fb <= 1; fb++) {
            int fd = open(img, O_RDWR | O_CREAT | O_TRUNC, 0666);
            filsys_mkfs_opts_t opts = {0};
            opts.blocks = 70000;
            opts.flavor = fb ? FILSYS_FLAVOR_FREEBSD : FILSYS_FLAVOR_OPENBSD;
            uint64_t written = 0;
            const char *err = NULL;
            filsys_t *fs = NULL;
            int made = fd >= 0 && ftruncate(fd, (off_t)70000 * 512) == 0 &&
                       filsys_mkfs(id, &filsys_io_file, fd, 0, &opts, &written, &err) == 0;
            if (made && filsys_open(&fs, id, img, 0, 0, 0, 0, NULL) == 0) {
                made = filsys_mkdir(fs, "/a", 0755, 0, 0) == 0 &&
                       filsys_mkdir(fs, "/a/b", 0755, 0, 0) == 0;
                filsys_close(fs);
            }
            char what[96];
            snprintf(what, sizeof what, "ufs%d %s: the walk %s directory depths", v,
                     fb ? "FreeBSD" : "OpenBSD", fb ? "finds" : "finds no");
            ok(what, made && findfs_says(img, "directory depths") == fb);
            if (fd >= 0)
                close(fd);
        }
    }
    unlink(img);
}

/* Inode generation numbers: FreeBSD's and OpenBSD's newfs use all 32 bits,
 * NetBSD's never the top one. */
static void test_ufs_generations(void) {
    const char *img = "test_matrix_gens.img", *cmd = "./findfs.filsys -V test_matrix_gens.img 2>&1";
    int fd = open(img, O_RDWR | O_CREAT | O_TRUNC, 0666);
    filsys_mkfs_opts_t opts = {0};
    opts.blocks = 8000;
    opts.flavor = FILSYS_FLAVOR_NETBSD;
    uint64_t written = 0;
    const char *err = NULL;
    int made = fd >= 0 && ftruncate(fd, (off_t)8000 * 512) == 0 &&
               filsys_mkfs(FILSYS_UFS1, &filsys_io_file, fd, 0, &opts, &written, &err) == 0;
    const byte_order_ops_t *bo = filsys_getformat(FILSYS_UFS1).bo;
    uint8_t w[4], g[4];
    off_t tab = 0;
    if (made && pread(fd, w, 4, 8192 + 16) == 4 && pread(fd, g, 4, 8192 + 52) == 4)
        tab = (off_t)bo->get32(w) * bo->get32(g);
    for (int i = 3; made && i < 120; i++) {      /* spare inodes, as newfs leaves them */
        bo->put32(g, (uint32_t)i * 1234567u);
        made = tab && pwrite(fd, g, 4, tab + i * 128 + 108) == 4;
    }
    for (int high = 0; high < 3; high++) {
        const char *out = "";
        if (high) {
            /* first one whose top bit is set in one byte order only */
            bo->put32(g, high == 1 ? 0x9e000012u : 0x9e3779b9u);
            made = made && pwrite(fd, g, 4, tab + 5 * 128 + 108) == 4;
        }
        if (made)
            out = tool_says(cmd);
        ok(high == 2 ? "ufs1: a generation number of 32 bits is not NetBSD's"
           : high ? "ufs1: a number swapped by newfs -B is still NetBSD's"
                  : "ufs1: many low generation numbers say NetBSD without doubt",
           made && strstr(out, high == 2 ? "made by: FreeBSD" : "made by: NetBSD:") != NULL);
    }
    if (fd >= 0)
        close(fd);
    unlink(img);
}

/* FreeBSD keeps each directory's depth below the root in its inode, one more
 * than its parent's, and its fsck asks to start tracking depths when a
 * directory below the root has 0; the other systems have no such field. */
static void test_ufs_dirdepth(void) {
    static const struct { int ed, flavor, blocks; off_t sbat; int at, want_ab; } t[] = {
        { FILSYS_UFS1, FILSYS_FLAVOR_FREEBSD, 8000,  8192,  4,   1 },
        { FILSYS_UFS2, FILSYS_FLAVOR_FREEBSD, 70000, 65536, 240, 1 },
        { FILSYS_UFS1, FILSYS_FLAVOR_NETBSD,  8000,  8192,  4,   0 },
        { FILSYS_UFS2, FILSYS_FLAVOR_OPENBSD, 70000, 65536, 240, 0 },
    };
    for (size_t k = 0; k < sizeof t / sizeof t[0]; k++) {
        const char *img = "test_matrix_depth.img";
        int fd = open(img, O_RDWR | O_CREAT | O_TRUNC, 0666);
        filsys_mkfs_opts_t opts = {0};
        opts.blocks = (uint64_t)t[k].blocks;
        opts.flavor = t[k].flavor;
        uint64_t written = 0;
        const char *err = NULL;
        int made = fd >= 0 && ftruncate(fd, (off_t)t[k].blocks * 512) == 0 &&
                   filsys_mkfs(t[k].ed, &filsys_io_file, fd, 0, &opts, &written, &err) == 0;
        filsys_t *fs = NULL;
        uint32_t ia = 0, ib = 0, ic = 0;
        int bad = !made || filsys_open(&fs, t[k].ed, img, 0, 0, 0, 0, NULL) != 0;
        if (!bad) {
            bad |= filsys_mkdir(fs, "/a", 0755, 0, 0) != 0;
            bad |= filsys_mkdir(fs, "/a/b", 0755, 0, 0) != 0;
            bad |= filsys_mkdir(fs, "/c", 0755, 0, 0) != 0;
            bad |= filsys_walk(fs, 2, "a", &ia) != 0;
            bad |= filsys_walk(fs, ia, "b", &ib) != 0;
            bad |= filsys_walk(fs, 2, "c", &ic) != 0;
            /* move b under c: its depth is c's, plus one */
            bad |= filsys_rename(fs, "/a/b", "/c/b", 0, 0) != 0;
            filsys_close(fs);
        }
        const byte_order_ops_t *bo = filsys_getformat(t[k].ed).bo;
        uint8_t sb[1536];
        uint32_t isz = t[k].ed == FILSYS_UFS2 ? 256 : 128;
        int rd = !bad && pread(fd, sb, sizeof sb, t[k].sbat) == (ssize_t)sizeof sb;
        uint32_t depth[3] = { 99, 99, 99 };
        const uint32_t ino[3] = { ia, ib, ic };
        for (int i = 0; rd && i < 3; i++) {
            uint8_t w[4];
            uint32_t ipg = bo->get32(sb + 184), fpg = bo->get32(sb + 188), inopb = bo->get32(sb + 120);
            uint32_t fsize = bo->get32(sb + 52), frag = bo->get32(sb + 56), iblkno = bo->get32(sb + 16);
            off_t fsba = (off_t)(ino[i] / ipg) * fpg + iblkno + (off_t)((ino[i] % ipg) / inopb) * frag;
            off_t at = fsba * fsize + (off_t)(ino[i] % inopb) * isz + t[k].at;
            if (pread(fd, w, 4, at) == 4)
                depth[i] = bo->get32(w);
        }
        char what[128];
        snprintf(what, sizeof what, "%s -T %s: directory depths /a=%u /c=%u moved b=%u",
                 t[k].ed == FILSYS_UFS2 ? "ufs2" : "ufs1", ffs_flavor_name(t[k].flavor),
                 depth[0], depth[2], depth[1]);
        if (!rd)
            printf("# depth test: made=%d bad=%d err=%s\n", made, bad, err ? err : "-");
        ok(what, rd && (t[k].want_ab ? (depth[0] == 1 && depth[2] == 1 && depth[1] == 2)
                                     : (depth[0] == 0 && depth[1] == 0 && depth[2] == 0)));
        if (fd >= 0)
            close(fd);
        unlink(img);
    }
}

/* The old inodes (fs_inodefmt -1, fs_maxsymlinklen 0), which newfs -O 0 makes in OpenBSD to 7.4, NetBSD and
 * DragonFly: findfs names the form 43bsd and the tell is there for every flavour, FreeBSD's too (the tell says
 * which systems can have made it; the volume's other marks then disagree).  A volume with 4.4BSD inodes never
 * says it.  Real volumes of the three systems are judged by tools/judge. */
static void test_ufs_43bsd(void) {
    static const int fl[] = { FILSYS_FLAVOR_44BSD, FILSYS_FLAVOR_OPENBSD, FILSYS_FLAVOR_NETBSD,
                              FILSYS_FLAVOR_FREEBSD };
    const byte_order_ops_t *bo = filsys_getformat(FILSYS_UFS1).bo;
    for (size_t k = 0; k < sizeof fl / sizeof fl[0]; k++) {
        const char *img = "test_matrix_ifmt.img";
        int fd = open(img, O_RDWR | O_CREAT | O_TRUNC, 0666);
        filsys_mkfs_opts_t opts = {0};
        opts.blocks = 8000;
        opts.flavor = fl[k];
        uint64_t written = 0;
        const char *err = NULL;
        int made = fd >= 0 && ftruncate(fd, 8000L * 512) == 0 &&
                   filsys_mkfs(FILSYS_UFS1, &filsys_io_file, fd, 0, &opts, &written, &err) == 0;
        char cmd[96], what[128];
        const char *out = "";
        snprintf(cmd, sizeof cmd, "./findfs.filsys -V %s", img);
        if (made)
            out = tool_says(cmd);
        snprintf(what, sizeof what, "ufs1 -T %s: 4.4BSD inodes, no 43bsd", ffs_flavor_name(fl[k]));
        ok(what, made && strstr(out, "43bsd") == NULL);
        uint8_t w[8];
        bo->put32(w, 0);                  /* fs_maxsymlinklen 0 */
        bo->put32(w + 4, 0xffffffffu);    /* fs_inodefmt -1 */
        made = made && pwrite(fd, w, 8, 8192 + 1320) == 8;
        if (made)
            out = tool_says(cmd);
        snprintf(what, sizeof what, "ufs1 -T %s with the old inodes: tell and form 43bsd",
                 ffs_flavor_name(fl[k]));
        ok(what, made && strstr(out, "fs_inodefmt -1 (43bsd)") != NULL &&
                     strstr(out, "(43bsd form") != NULL);
        if (fl[k] != FILSYS_FLAVOR_FREEBSD) {
            char want[48];
            snprintf(want, sizeof want, "43bsd form, %s", fl[k] == FILSYS_FLAVOR_44BSD ? "44bsd"
                                                                                   : ffs_flavor_name(fl[k]));
            snprintf(what, sizeof what, "ufs1 -T %s with the old inodes is still named for it",
                     ffs_flavor_name(fl[k]));
            ok(what, made && strstr(out, want) != NULL);
        } else {
            /* FreeBSD never makes these: its marks and the tell disagree, and the tell's three are not FreeBSD */
            ok("ufs1 -T freebsd with the old inodes: the tells disagree, FreeBSD is not alone",
               made && strstr(out, "the tells disagree") != NULL);
        }
        if (fd >= 0)
            close(fd);
        unlink(img);
    }
}

static void test_ufs_last_ncyl(void) {
    static const struct { int flavor; const char *name; uint16_t ncyl; } fl[] = {
        { FILSYS_FLAVOR_44BSD,   "44bsd",   0 },
        { FILSYS_FLAVOR_OPENBSD, "openbsd", 0 },
        { FILSYS_FLAVOR_NETBSD,  "netbsd",  1 },
        { FILSYS_FLAVOR_FREEBSD, "freebsd", 1 },
    };
    /* NetBSD's newfs leaves a UFS1 volume that FreeBSD's could have made, and it
     * works the same for both: it is named for the parent */
    static const char *const shown[] = { "4.4BSD form, 44bsd", "4.4BSD form, OpenBSD",
                                         "4.4BSD form, FreeBSD", "4.4BSD form, FreeBSD" };
    static const char *const shown2[] = { NULL, "64-bit addresses, OpenBSD",
                                          "64-bit addresses, NetBSD", "64-bit addresses, FreeBSD" };
    for (size_t k = 0; k < sizeof fl / sizeof fl[0]; k++) {
        const char *img = "test_matrix_ncyl.img";
        int fd = open(img, O_RDWR | O_CREAT | O_TRUNC, 0666);
        filsys_mkfs_opts_t opts = {0};
        opts.blocks = 8000;
        opts.flavor = fl[k].flavor;
        uint64_t written = 0;
        const char *err = NULL;
        uint8_t sb[1536], cg[32];
        int made = fd >= 0 && ftruncate(fd, 8000L * 512) == 0 &&
                   filsys_mkfs(FILSYS_UFS1, &filsys_io_file, fd, 0, &opts,
                               &written, &err) == 0 &&
                   pread(fd, sb, sizeof sb, 8192) == (ssize_t)sizeof sb;
        const byte_order_ops_t *bo = filsys_getformat(FILSYS_UFS1).bo;
        uint32_t ncg = made ? bo->get32(sb + 44) : 0;
        made = made && ncg > 1 &&
               pread(fd, cg, sizeof cg,
                     ((off_t)(ncg - 1) * bo->get32(sb + 188) + bo->get32(sb + 12)) *
                         bo->get32(sb + 52)) == (ssize_t)sizeof cg;
        char what[96];
        snprintf(what, sizeof what, "ufs1 -T %s: last group's cylinder count is %u",
                 fl[k].name, fl[k].ncyl);
        ok(what, made && bo->get16(cg + 16) == fl[k].ncyl);
        if (made) {
            uint8_t first[32];
            ok("ufs1 other groups' cylinder count is 1",
               pread(fd, first, sizeof first, (off_t)bo->get32(sb + 12) * bo->get32(sb + 52)) ==
                       (ssize_t)sizeof first && bo->get16(first + 16) == 1);
        }
        if (fd >= 0)
            close(fd);
        char cmd[256];
        const char *out = "";
        snprintf(cmd, sizeof cmd, "./findfs.filsys %s 2>&1", img);
        out = tool_says(cmd);
        snprintf(what, sizeof what, "ufs1 -T %s: findfs names it %s", fl[k].name, fl[k].name);
        ok(what, strstr(out, shown[k]) != NULL);
        unlink(img);

        if (!shown2[k])
            continue;
        fd = open(img, O_RDWR | O_CREAT | O_TRUNC, 0666);
        made = fd >= 0 && ftruncate(fd, 70000L * 512) == 0;
        opts.blocks = 70000;
        made = made && filsys_mkfs(FILSYS_UFS2, &filsys_io_file, fd, 0, &opts,
                                   &written, &err) == 0;
        if (fd >= 0)
            close(fd);
        out = tool_says(cmd);
        snprintf(what, sizeof what, "ufs2 -T %s: findfs names it %s", fl[k].name, fl[k].name);
        ok(what, made && strstr(out, shown2[k]) != NULL);
        unlink(img);
    }
}

static void test_ufs_full_tail(void) {
    const char *img = "test_matrix_tail.img";
    static uint8_t data[8000], back[8000], big[16384];
    for (size_t i = 0; i < sizeof data; i++)
        data[i] = (uint8_t)(i * 11 + 1);
    filsys_t *fs = NULL;
    uint32_t root, ino[8] = { 0 };
    filsys_inode_t ip;
    unlink(img);
    int made = mkfs_image(FILSYS_UFS1, img, 8000, NULL) == 0 &&
               filsys_open(&fs, FILSYS_UFS1, img, 0, 0, 0, 0, NULL) == 0;
    char path[16];
    for (int i = 0; made && i < 8; i++) {    /* one fragment each */
        snprintf(path, sizeof path, "/s%d", i);
        made = filsys_create(fs, path, 0644, 0, 0, NULL) == 0 &&
               filsys_lookup(fs, path, &ino[i], &ip) == 0 &&
               filsys_write_ino(fs, ino[i], data + i, 700, 0) == 700;
    }
    if (made) {
        made = filsys_create(fs, "/fill", 0644, 0, 0, NULL) == 0 &&
               filsys_lookup(fs, "/fill", &root, &ip) == 0;
        off_t at = 0;
        while (made && filsys_write_ino(fs, root, big, sizeof big, at) > 0)
            at += sizeof big;
    }
    ok("ufs1: full tail: filled", made);
    if (!made) {
        if (fs)
            filsys_close(fs);
        return;
    }
    ok("ufs1: full tail: a whole block more is refused",
       filsys_write_ino(fs, ino[0], data, 8000, 20000) == -ENOSPC);
    /* free the fragments after s0, and grow it into them */
    ok("ufs1: full tail: two neighbours removed",
       filsys_unlink(fs, "/s1", 0) == 0 && filsys_unlink(fs, "/s2", 0) == 0);
    memcpy(back, data, 700);
    ok("ufs1: full tail: an append within the block",
       filsys_write_ino(fs, ino[0], data + 700, 3000, 700) == 3000);
    memset(back, 0, sizeof back);
    ok("ufs1: full tail: the file reads",
       filsys_read_ino(fs, ino[0], back, 3700, 0) == 3700 &&
       !memcmp(back, data, 700) && !memcmp(back + 700, data + 700, 3000));
    ok("ufs1: full tail: the next file keeps its bytes",
       filsys_read_ino(fs, ino[3], back, 700, 0) == 700 && !memcmp(back, data + 3, 700));
    ok("ufs1: full tail: truncated longer",
       filsys_truncate(fs, "/s0", 5000) == 0 &&
       filsys_read_ino(fs, ino[0], back, 5000, 0) == 5000 && back[4999] == 0 &&
       !memcmp(back, data, 700));
    ok("ufs1: full tail: clean", filsys_check(fs) == 0);
    filsys_close(fs);
    unlink(img);
}

/* V9's superblock as V9's own mkfs wrote it on a Sun-3 disk: the 68000's
 * 2-byte alignment of longs.  A round trip through filsys alone cannot catch a
 * wrong layout, so the offsets are pinned here.  In VAX byte order (-o
 * byteorder=le) the VAX's 4-byte offsets hold. */
static void test_explicit_edition_geom(void);

/* A V6 free-list block whose count is more than it has room for: the free
 * blocks are counted as the volume is opened, and the count must stop there.
 * The walk past the array shows only under the sanitizers. */
static void test_v6_bad_chain_count(void) {
    const char *img = "t_v6chain.img";
    uint8_t sb[4], bad[2] = {0xff, 0xff};
    filsys_t *fs = NULL;
    filsys_statfs_t st;

    int made = mkfs_image(FILSYS_V6, img, 4000, NULL) == 0;
    int fd = made ? open(img, O_RDWR) : -1;
    /* s_nfree and s_free[0], the block holding the rest of the list */
    made = fd >= 0 && pread(fd, sb, 4, 512 + 4) == 4;
    uint32_t nfree = made ? sb[0] | sb[1] << 8 : 0;
    uint32_t chain = made ? sb[2] | sb[3] << 8 : 0;
    made = made && chain != 0 && pwrite(fd, bad, 2, (off_t)chain * 512) == 2;
    if (fd >= 0)
        close(fd);
    ok("v6 damaged chain: volume made", made);
    ok("v6 damaged chain: opens read-only",
       made && filsys_open(&fs, FILSYS_V6, img, 1, 0, 0, 0, NULL) == 0);
    ok("v6 damaged chain: counts only the list's head",
       fs && filsys_statfs(fs, &st) == 0 && st.bfree == nfree);
    if (fs)
        filsys_close(fs);
    unlink(img);
}

static void test_v9_layout(void) {
    static char be[] = "be", le[] = "le";
    const char *img = "test_matrix_v9layout.img";
    for (int vax = 0; vax < 2; vax++) {
        filsys_geom_t geom = { 8192, FILSYS_FREEMAP_LIST, vax ? le : be };
        uint8_t sb[256];
        memset(sb, 0, sizeof sb);
        unlink(img);
        int made = mkfs_image(FILSYS_V9, img, 1000, &geom) == 0;
        int fd = made ? open(img, O_RDONLY) : -1;
        int got = fd >= 0 && pread(fd, sb, sizeof sb, 8192) == (ssize_t)sizeof sb;
        if (fd >= 0)
            close(fd);
        const uint8_t *fsize = sb + (vax ? 4 : 2);
        const uint8_t *nfree = sb + (vax ? 248 : 244);
        uint32_t blocks = vax ? (uint32_t)fsize[0] | (uint32_t)fsize[1] << 8
                              : (uint32_t)fsize[2] << 8 | fsize[3];
        unsigned cached = vax ? (unsigned)(nfree[0] | nfree[1] << 8)
                              : (unsigned)(nfree[0] << 8 | nfree[1]);
        ok(vax ? "v9 VAX order: s_fsize at 4, s_nfree at 248"
               : "v9 Sun-3: s_fsize at 2, s_nfree at 244",
           got && blocks == 1000 && cached > 0 && cached <= 946);
        unlink(img);
    }
}

/* Naming the edition must not lose the geometry that detection would find. */
static void test_explicit_edition_geom(void) {
    static char be[] = "be", le[] = "le";
    static const int eds[] = { FILSYS_V8, FILSYS_V9, FILSYS_V9, FILSYS_V9, FILSYS_V10,
                               FILSYS_V9, FILSYS_V9 };
    const filsys_geom_t geoms[] = {
        { 4096, FILSYS_FREEMAP_BITMAP, le }, { 8192, FILSYS_FREEMAP_BITMAP, be },
        { 8192, FILSYS_FREEMAP_LIST, le },   { 8192, FILSYS_FREEMAP_BITMAP, le },
        { 4096, FILSYS_FREEMAP_BITMAP, le },
        { 1024, FILSYS_FREEMAP_LIST, le },   { 4096, FILSYS_FREEMAP_BITMAP, le },
    };
    const char *img = "test_matrix_geom.img";
    for (size_t i = 0; i < sizeof eds / sizeof eds[0]; i++) {
        char what[96];
        snprintf(what, sizeof what, "explicit edition %d, geometry %zu: clean", eds[i], i);
        unlink(img);
        filsys_t *fs = NULL;
        ok(what, mkfs_image(eds[i], img, 2000, &geoms[i]) == 0 &&
                 filsys_open(&fs, eds[i], img, 1, 0, 0, 0, NULL) == 0 &&
                 filsys_check(fs) == 0);
        if (fs)
            filsys_close(fs);
        unlink(img);
    }
}

/* A simulator's disk file stops at the last block the guest wrote. */
static void test_short_v8_image(void) {
    const char *img = "test_matrix_short.img";
    filsys_geom_t geom = { 1024, FILSYS_FREEMAP_LIST, NULL };
    unlink(img);
    /* mkfs.filsys keeps the root directory in the last block, so rather than
     * cut the file, claim 65 blocks more than it holds: s_fsize 3065. */
    static const uint8_t fsize[4] = { 3065 & 0xff, 3065 >> 8, 0, 0 };
    int made = mkfs_image(FILSYS_V8, img, 3000, &geom) == 0;
    int fd = made ? open(img, O_RDWR) : -1;
    if (fd >= 0 && pwrite(fd, fsize, sizeof fsize, 1024 + 4) != (ssize_t)sizeof fsize) {
        close(fd);
        fd = -1;
    }
    filsys_detect_t det;
    const char *why = NULL;
    ok("v8: a disk file a few blocks short is still detected",
       fd >= 0 && filsys_detect(&det, fd, 0, 3000 * 1024, -1, &why) == 0 &&
       det.edition == FILSYS_V8);
    if (fd >= 0)
        close(fd);
    unlink(img);
}

/* Link counts at their limits.  The byte formats stop at 127 (EMLINK) rather
 * than wrap the count on disk; a V7 directory with more than 253
 * subdirectories has a count past a byte, which the check must take in full. */
static void test_link_limits(void) {
    static const struct { int edition; const char *name; int subdirs; } t[] = {
        { FILSYS_V1, "v1", 0 }, { FILSYS_V6, "v6", 0 }, { FILSYS_V7, "v7", 300 },
    };
    for (size_t i = 0; i < sizeof t / sizeof t[0]; i++) {
        char img[64], what[96], path[32];
        snprintf(img, sizeof img, "test_matrix_links_%s.img", t[i].name);
        unlink(img);
        filsys_t *fs;
        if (mkfs_image(t[i].edition, img, 4000, NULL) != 0 ||
            filsys_open(&fs, t[i].edition, img, 0, 0, 0, 0, NULL)) {
            ok("link limits: image", 0);
            unlink(img);
            continue;
        }
        uint32_t ino;
        filsys_inode_t ip;
        if (!t[i].subdirs) {
            filsys_create(fs, "/f", 0644, 0, 0, NULL);
            int rc = 0, n = 1;
            while (n < 200) {
                snprintf(path, sizeof path, "/l%d", n);
                if ((rc = filsys_link(fs, "/f", path)) != 0)
                    break;
                n++;
            }
            snprintf(what, sizeof what, "%s: the 128th link is EMLINK", t[i].name);
            ok(what, n == 127 && rc == -EMLINK &&
                     filsys_lookup(fs, "/f", &ino, &ip) == 0 && ip.nlink == 127);
            filsys_mkdir(fs, "/d", 0755, 0, 0);
            for (n = 0; n < 200; n++) {
                snprintf(path, sizeof path, "/d/%d", n);
                if ((rc = filsys_mkdir(fs, path, 0755, 0, 0)) != 0)
                    break;
            }
            snprintf(what, sizeof what, "%s: mkdir in a full directory is EMLINK", t[i].name);
            ok(what, n == 125 && rc == -EMLINK);
            filsys_mkdir(fs, "/e", 0755, 0, 0);
            snprintf(what, sizeof what, "%s: rename into a full directory is EMLINK", t[i].name);
            ok(what, filsys_rename(fs, "/e", "/d/e", 0, 0) == -EMLINK &&
                     filsys_lookup(fs, "/e", &ino, &ip) == 0);
        } else {
            filsys_mkdir(fs, "/d", 0755, 0, 0);
            int n;
            for (n = 0; n < t[i].subdirs; n++) {
                snprintf(path, sizeof path, "/d/%d", n);
                if (filsys_mkdir(fs, path, 0755, 0, 0) != 0)
                    break;
            }
            snprintf(what, sizeof what, "%s: %d subdirectories", t[i].name, t[i].subdirs);
            ok(what, n == t[i].subdirs && filsys_lookup(fs, "/d", &ino, &ip) == 0 &&
                     ip.nlink == t[i].subdirs + 2);
        }
        snprintf(what, sizeof what, "%s: the check agrees with the link counts", t[i].name);
        ok(what, filsys_check(fs) == 0);
        filsys_close(fs);
        unlink(img);
    }
}

/* A kernel mount's way in: filsys_open_io, asked for "unix" (and, for the V8
 * family, to find the geometry), on a transport that is not the file one. */
static int tio_read(struct filsys_edition *fs, void *buf, size_t n, off_t off) {
    return pread(*(int *)fs->io_state, buf, n, off) == (ssize_t)n ? 0 : -EIO;
}
static int tio_write(struct filsys_edition *fs, const void *buf, size_t n, off_t off) {
    (void)fs; (void)buf; (void)n; (void)off;
    return -EROFS;
}
static const filsys_io_t tio = { tio_read, tio_write, NULL, NULL };

/* The 32-bit machines' division, against the hardware's. */
static void test_div_32(void) {
    unsigned long long x = 88172645463325252ULL;
    int bad = 0;
    for (long i = 0; i < 200000; i++) {
        x ^= x << 13; x ^= x >> 7; x ^= x << 17;
        unsigned long long n = i % 7 ? x >> (x % 64) : ~0ULL - (unsigned)(i % 100);
        uint32_t d = (uint32_t)(x >> 29) >> (x % 32);
        if (i % 11 == 0)
            d = 0xffffffffu - (uint32_t)(i % 100);
        if (i % 13 == 0)
            d = 65534u + (uint32_t)(i % 4);
        if (!d)
            d = 1;
        bad += filsys_div_32(n, d) != n / d;
    }
    ok("64-by-32-bit division without the hardware's", !bad);
}

static void test_open_io_detects(void) {
    static char be[] = "be", le[] = "le";
    static const struct { int edition, blocks; filsys_geom_t geom; int given; } t[] = {
        { FILSYS_V6, 2000, {0, -1, NULL}, 0 },   { FILSYS_V7, 2000, {0, -1, NULL}, 0 },
        { FILSYS_BSD29, 2000, {0, -1, NULL}, 0 }, { FILSYS_BSD211, 2000, {0, -1, NULL}, 0 },
        { FILSYS_SVR2, 2000, {0, -1, NULL}, 0 }, { FILSYS_SVR4, 2000, {0, -1, NULL}, 0 },
        { FILSYS_V8, 2000, {4096, FILSYS_FREEMAP_BITMAP, le}, 0 },
        { FILSYS_V9, 1000, {8192, FILSYS_FREEMAP_LIST, be}, 1 },
        { FILSYS_V9, 1000, {8192, FILSYS_FREEMAP_LIST, le}, 1 },
        { FILSYS_V9, 2000, {1024, FILSYS_FREEMAP_LIST, le}, 1 },
        { FILSYS_V10, 2000, {4096, FILSYS_FREEMAP_BITMAP, le}, 1 },
    };
    const char *img = "test_matrix_openio.img";
    for (size_t i = 0; i < sizeof t / sizeof t[0]; i++) {
        char what[96];
        unlink(img);
        int made = mkfs_image(t[i].edition, img, t[i].blocks,
                              t[i].geom.blocksize ? &t[i].geom : NULL) == 0;
        int fd = made ? open(img, O_RDONLY) : -1;
        uint64_t size = fd >= 0 ? (uint64_t)lseek(fd, 0, SEEK_END) : 0;
        filsys_detect_t det;
        const char *why = NULL;
        int found = fd >= 0 && filsys_detect(&det, fd, 0, size, FILSYS_UNIX, &why) == 0;
        /* given: the V8 family named, its geometry left to be found */
        int ask = t[i].given ? t[i].edition : FILSYS_UNIX;
        filsys_t *fs = NULL;
        int rc = found ? filsys_open_io(&fs, ask, &tio, &fd, size, 1, 0, 0, NULL, 0, &why) : -1;
        snprintf(what, sizeof what, "open through a transport, case %zu: found and clean", i);
        ok(what, rc == 0 && filsys_edition(fs) == (t[i].given ? ask : det.edition) &&
                 filsys_check(fs) == 0);
        if (rc == 0)
            filsys_close(fs);
        if (fd >= 0)
            close(fd);
        unlink(img);
    }
    /* noise is nobody's */
    int fd = open(img, O_RDWR | O_CREAT | O_TRUNC, 0666);
    uint8_t junk[4096];
    memset(junk, 0x5a, sizeof junk);
    for (int i = 0; i < 64; i++)
        if (write(fd, junk, sizeof junk) != (ssize_t)sizeof junk)
            break;
    filsys_t *fs = NULL;
    const char *why = NULL;
    ok("open through a transport: a disk of noise is refused",
       filsys_open_io(&fs, FILSYS_UNIX, &tio, &fd, 64 * sizeof junk, 1, 0, 0, NULL, 0, &why) == -EINVAL &&
       why != NULL);
    close(fd);
    unlink(img);
}

int main(void) {
    /* The slow soak (fault injection x editions, exhaustive crash-prefix
     * enumeration, property-based op sequences) runs only when
     * FILSYS_SLOW_TESTS is set: `make check` is a fast gate by default, and
     * `./configure --enable-slow-tests` opts the soak back in.  FILSYS_ONLY
     * narrows that to a single phase (see the comment above fault_test). */
    const char *slow_env = getenv("FILSYS_SLOW_TESTS");
    int slow = slow_env && slow_env[0] && strcmp(slow_env, "0") != 0;
    g_only = getenv("FILSYS_ONLY");
    g_mut  = getenv("FILSYS_MUT");
    test_zero_image();
    test_detect_devices();
    test_rename_over_dir_deferred();
    test_mkfs_used_disk();
    test_v9_layout();
    test_explicit_edition_geom();
    test_short_v8_image();
    test_link_limits();
    test_fsck_dangling_entry();
    test_fsck_dups();
    test_ufs_cgsize();
    test_ufs_last_ncyl();
    test_ufs_tells();
    test_ufs_clusters();
    test_ufs_group_layout();
    test_ufs_walk();
    test_ufs_generations();
    test_ufs_43bsd();
    test_ufs_dirdepth();
    test_ufs_flags_by_system();
    test_ufs2_openbsd_flags_no_hashes();
    test_ufs_openbsd_cgsize();
    test_ufs2_check_hashes();
    test_ufs_root_tells();
    test_ufs_solaris();
    test_devnum();
    test_v6_bad_chain_count();
    test_ufs_full_tail();
    test_open_io_detects();
    test_div_32();

    int phase = g_only && g_only[0];
    int want_fast  = !phase;
    int want_fault = phase ? !strcmp(g_only, "fault")     : slow;
    int want_crash = phase ? !strcmp(g_only, "crash")     : slow;
    int want_prop  = phase ? !strcmp(g_only, "property")  : slow;

    if (want_fast) {
        for (size_t i = 0; ; i++) {
            struct fmt f;
            int frc = fmt_at(i, &f);
            if (!frc)
                break;
            if (frc < 0 || f.nowrite)
                continue;
            run(&f);
        }
        mkfs_validation();
        mkfs_cleanliness();
        statfs_fsck_agreement();
        badino_consistency();
        mknod_regular();
        namelength();
        v6_large_file();
        v7_triple_indirect();
        bitmap_roundtrip();
        bsd211_dir_chunk_test();
    bsd211_dir_framing();
        crash_consistency();
        durability_test();
        instrument_test();
        range_check_test();
        damaged_count_tests();
        disklabel_refusal_tests();
        mkfs_number_tests();
        active_partition_tests();
        extract_tests();
        free_error_tests();
        dir_hole_test();
        readdir_randomized();
        rename_semantics();
        dir_link_semantics();
        findfs_self_detect();
        pdp7_misdetect_tests();
        transport_mount_tests();
        query_eof_declines();
        stat_blocks_eio();
        review_regressions();
        bmap_extent();
        unixpc_tests();
    }
    if (want_fault) fault_test();
    if (want_crash) crash_prefix_test();
    if (want_prop)  property_sequences();
    if (!phase && !slow)
        skip("fault injection, crash prefixes and property sequences",
             "slow: set FILSYS_SLOW_TESTS or configure --enable-slow-tests");
    if (!phase)
        for (size_t i = 0; ; i++) {
            const filsys_format_t *f = filsys_format_nth(i);
            if (!f)
                break;
            filsys_desc_t d = filsys_getformat(f->edition);
            if (d.ops && d.nowrite)
                skip_for(f->name, "tests that write to an opened volume",
                         "filsys does not write it yet; mkfs, fsck and detection "
                         "are tested");
        }
    if (failures) {
        printf("%d failure(s)\n", failures);
        return 1;
    }
    printf("PASS\n");
    return 0;
}
