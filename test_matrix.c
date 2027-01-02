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
#include "test_matrix.h"
#include <pthread.h>

static int failures;

void ok(const char *what, int cond) {
    printf("%s %s\n", cond ? "ok  " : "FAIL", what);
    if (!cond)
        failures++;
}

/* A test this platform or edition cannot support is not run, and says so. */
void skip(const char *what, const char *why) {
    printf("skip %s: %s\n", what, why);
}
void skip_for(const char *edition, const char *what, const char *why) {
    printf("skip %s %s: %s\n", edition, what, why);
}

/* Create a fresh filesystem image through the library (filsys_mkfs), replacing
 * the old shell-out to ./mkfs.filsys.  `blocks` is the volume size (0 = PDP-7's
 * fixed RB09 geometry); `geom` is an optional V8-family geometry override.
 * Returns 0 on success, -1 on failure (including a mkfs that rejects its
 * arguments).  The image is created (or truncated) to the final written size. */
int mkfs_image(int edition, const char *img, int blocks,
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
int run_argv(const char *const argv[], char *out, size_t n) {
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
const char *tool_run(const char *cmd, int *status) {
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

const char *tool_says(const char *cmd) {
    return tool_run(cmd, NULL);
}

/* Append the whole of `from` to `to`, made if it is not there. */
int append_file(const char *from, const char *to) {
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
int set_size(const char *path, off_t n) {
    int fd = open(path, O_WRONLY | O_CREAT, 0666);
    int rc = fd >= 0 ? ftruncate(fd, n) : -1;
    if (fd >= 0)
        close(fd);
    return rc;
}

/* Leave only the last line of s. */
void last_line(char *s) {
    size_t n = strlen(s), a = n && s[n - 1] == '\n' ? n - 1 : n;
    while (a && s[a - 1] != '\n')
        a--;
    memmove(s, s + a, n - a + 1);
}

/* Copy n bytes of one file to another, the rest of the target kept. */
int copy_at(const char *from, off_t at, const char *to, off_t where, size_t n) {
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
int fsck_is_clean(const char *name, const char *img) {
    char cmd[512];
    snprintf(cmd, sizeof cmd, "./fsck.filsys -f -v %s %s", name, img);
    const char *out = tool_says(cmd);
    return strstr(out, "errors=0") && strstr(out, "missing=0") && strstr(out, "dup=0");
}

/* Run fsck -f and return whether it reports no duplicate blocks (the aliasing
 * invariant -- leaks are acceptable, but a block in two places is not). */
int fsck_dup_zero(const char *name, const char *img) {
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
filsys_fail_class_t classify_image(int edition, const char *img) {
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
int fsck_recover_clean(const char *name, const char *img) {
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
int fsck_free_counts(const char *name, const char *img,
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

/* Fill one row from the shared table; returns 0 past the end, -1 for a row with
 * no engine, 1 on success. */
int fmt_at(size_t i, struct fmt *out) {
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
    out->nblk    = (f->edition == FILSYS_PDP7) ? P7_KDATA : (uint32_t)out->blocks;
    out->direct  = (uint64_t)desc.ndaddr * desc.bsize;
    out->bsize   = desc.bsize;
    out->iflnk   = desc.iflnk != 0;
    out->maxfile = desc.ops->max_file(&desc);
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
        /* The old kernels' off_t is a signed long; UFS's is 64 bits. */
        ok("file ceiling fits the period off_t",
           filsys_getformat(f->edition).is_ufs || f->maxfile <= INT32_MAX);
        filsys_unlink(fs, "/big", 0);
    }

    /* Overflow boundaries: a negative offset, a size that would wrap the
     * uint32_t size field, an offset straddling the ceiling, and the truncate
     * mirror images.  Each must be rejected before any block is allocated. */
    {
        char one = 'x';
        filsys_create(fs, "/big", 0644, 0, 0, NULL);
        ok("write off=-1 EINVAL", filsys_write(fs, "/big", &one, 1, -1) == -EINVAL);
        /* At offset 1: SIZE_MAX passes every ceiling from there, and the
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

    /* A block number past 32 bits must not wrap onto the file's first blocks. */
    {
        uint32_t ino = 0;
        filsys_stat_t st;
        char a = 0, z = 0;
        int made = filsys_create(fs, "/wide", 0644, 0, 0, &ino) == 0 &&
                   filsys_write(fs, "/wide", "a", 1, 0) == 1 &&
                   filsys_stat_ino(fs, ino, &st) == 0;
        if (made && f->maxfile / st.blksize > UINT32_MAX) {
            off_t far = (off_t)st.blksize << 32;
            ok("write past 2^32 blocks",
               filsys_write(fs, "/wide", "z", 1, far) == 1 &&
               filsys_read(fs, "/wide", &a, 1, 0) == 1 && a == 'a' &&
               filsys_read(fs, "/wide", &z, 1, far) == 1 && z == 'z');
        }
        filsys_unlink(fs, "/wide", 0);
    }

    /* filsys_next_data over the deepest hole the format has. */
    {
        char one = 'x';
        uint32_t ino = 0;
        filsys_stat_t st;
        off_t end = (off_t)f->maxfile, next = -1;
        int made = filsys_create(fs, "/sp", 0644, 0, 0, &ino) == 0 &&
                   filsys_write(fs, "/sp", &one, 1, end - 1) == 1 &&
                   filsys_stat_ino(fs, ino, &st) == 0;
        off_t bs = made ? (off_t)st.blksize : 1;
        ok("next_data: over a hole to the last block",
           made && filsys_next_data(fs, ino, 0, &next) == 0 &&
           next == (end - 1) / bs * bs);
        ok("next_data: inside data",
           made && filsys_next_data(fs, ino, end - 1, &next) == 0 && next == end - 1);
        made = made && filsys_truncate(fs, "/sp", 0) == 0 &&
               filsys_write(fs, "/sp", &one, 1, 0) == 1 &&
               filsys_truncate(fs, "/sp", end) == 0 &&
               filsys_stat_ino(fs, ino, &st) == 0; /* PDP-7 may say one less */
        ok("next_data: no more data is the size",
           made && filsys_next_data(fs, ino, 0, &next) == 0 && next == 0 &&
           filsys_next_data(fs, ino, bs, &next) == 0 && next == (off_t)st.size);
        filsys_unlink(fs, "/sp", 0);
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
        if (frc < 0)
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
        if (!desc.ops)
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

/* A disk of zeroes is no file system: the editions say so, and promptly.
 * (An isize of 0 once set the free-inode count walking four billion inodes.) */
static void test_zero_image(void) {
    static const int eds[] = {
        FILSYS_PDP7, FILSYS_V1, FILSYS_V6, FILSYS_V7, FILSYS_V8, FILSYS_V9,
        FILSYS_V10, FILSYS_32V, FILSYS_COHERENT, FILSYS_XENIX, FILSYS_BSD29,
        FILSYS_BSD211, FILSYS_BSD41, FILSYS_SYSIII, FILSYS_SVR2, FILSYS_SVR4,
        FILSYS_RETROBSD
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
    static const int eds[] = { FILSYS_V6, FILSYS_V7, FILSYS_BSD211, FILSYS_V10,
                               FILSYS_RETROBSD };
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
        FILSYS_V8, FILSYS_V10, FILSYS_RETROBSD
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
        FILSYS_V8, FILSYS_V10, FILSYS_UFS1, FILSYS_RETROBSD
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

/* A file of a type one of the tied editions never writes settles which it is;
 * a mode they read differently settles that neither may be guessed.  The mode
 * is di_mode, little-endian, of inode 3.  is: the edition it opens as, or 0. */
static void test_open_io_ties(void) {
    static const struct {
        int edition; off_t at; uint16_t mode; int is; const char *what;
    } t[] = {
        { FILSYS_V7, 1024 + 128, 0010644, FILSYS_SYSIII, "a tie: a FIFO rules V7 out" },
        { FILSYS_V7, 1024 + 128, 0030644, FILSYS_V7,
          "a tie: a multiplexed file rules System III out" },
        { FILSYS_V8, 2048 + 128, 0100755, FILSYS_V8, "a tie: V8 or V10 with a plain file opens" },
        { FILSYS_V8, 2048 + 128, 0101755, 0, "a tie: V8 or V10 with bit 01000 does not" },
        { FILSYS_V8, 2048 + 128, 0105755, 0, "a tie: V8 or V10 with setuid and bit 01000 does not" },
    };
    const char *img = "test_matrix_tie.img";
    for (size_t i = 0; i < sizeof t / sizeof t[0]; i++) {
        unlink(img);
        int fd = mkfs_image(t[i].edition, img, 2000, NULL) == 0 ? open(img, O_RDWR) : -1;
        uint8_t mode[2] = { (uint8_t)t[i].mode, (uint8_t)(t[i].mode >> 8) };
        int made = fd >= 0 && pwrite(fd, mode, 2, t[i].at) == 2;
        uint64_t size = made ? (uint64_t)lseek(fd, 0, SEEK_END) : 0;
        filsys_t *fs = NULL;
        const char *why = NULL;
        int rc = made ? filsys_open_io(&fs, FILSYS_UNIX, &tio, &fd, size, 1, 0, 0, NULL, 0,
                                       &why) : -1;
        ok(t[i].what, made && (t[i].is ? rc == 0 && filsys_edition(fs) == t[i].is
                                       : rc == -EINVAL && why != NULL));
        /* the tools judge it by the same walk, and so say the same */
        filsys_detect_t d;
        memset(&d, 0, sizeof d);
        ok("the tools say what the drivers do",
           made && filsys_survey(&d, img, 0, FILSYS_SLICE_NONE, NULL) == 0 &&
           (t[i].is ? d.edition == t[i].is && !filsys_unsafe_tie(&d, 1)
                    : filsys_unsafe_tie(&d, 0)));
        if (rc == 0)
            filsys_close(fs);
        if (fd >= 0)
            close(fd);
        unlink(img);
    }
}

/* The superblock's free totals sit 8 bytes apart in V7 and System III, so a
 * volume that keeps them is told apart; with them stale, neither is guessed. */
static void test_stale_totals_tie(void) {
    const char *img = "test_matrix_totals.img";
    for (int stale = 0; stale < 2; stale++) {
        unlink(img);
        int fd = mkfs_image(FILSYS_V7, img, 2000, NULL) == 0 ? open(img, O_RDWR) : -1;
        const uint8_t zero[10] = { 0 };     /* s_tfree, s_tinode, s_m, s_n: byte 418 */
        int made = fd >= 0 && (!stale || pwrite(fd, zero, 10, 512 + 418) == 10);
        filsys_detect_t d;
        memset(&d, 0, sizeof d);
        int rc = made ? filsys_survey(&d, img, 0, FILSYS_SLICE_NONE, NULL) : -1;
        uint64_t size = made ? (uint64_t)lseek(fd, 0, SEEK_END) : 0;
        filsys_t *fs = NULL;
        const char *why = NULL;
        if (made && stale) {
            ok("a tie with System III is not opened to write",
               filsys_open_io(&fs, FILSYS_UNIX, &tio, &fd, size, 0, 0, 0, NULL, 0,
                              &why) == -EINVAL && why && strstr(why, "v7|sysiii"));
            fs = NULL;
            int ro = filsys_open_io(&fs, FILSYS_UNIX, &tio, &fd, size, 1, 0, 0, NULL, 0,
                                    &why);
            ok("nor remounted to write once open to read",
               !ro && filsys_only_readonly(fs));
            if (!ro)
                filsys_close(fs);
        }
        ok(stale ? "stale free totals leave V7 and System III tied"
                 : "a V7 volume's free totals rule System III out",
           rc == 0 && (stale ? d.neditions == 2 : d.edition == FILSYS_V7 &&
                                                  d.neditions == 1));
        if (fd >= 0)
            close(fd);
        unlink(img);
    }
}

/* A V7 volume in use has stale totals.  System III would read its s_n there,
 * a count no volume this size can hold. */
static void test_used_v7(void) {
    const char *img = "test_matrix_used.img";
    unlink(img);
    int fd = mkfs_image(FILSYS_V7, img, 2000, NULL) == 0 ? open(img, O_RDWR) : -1;
    const uint8_t stale[6] = { 0, 0, 9, 0, 9, 0 };      /* 9 free, 9 inodes */
    int made = fd >= 0 && pwrite(fd, stale, 6, 512 + 418) == 6;
    filsys_detect_t d;
    memset(&d, 0, sizeof d);
    ok("stale totals, but an impossible System III count: V7",
       made && filsys_survey(&d, img, 0, FILSYS_SLICE_NONE, NULL) == 0 &&
       d.edition == FILSYS_V7 && d.neditions == 1);
    if (fd >= 0)
        close(fd);
    unlink(img);
}

/* A volume name at System III's place, on a superblock whose totals are where
 * 32V keeps them, as System III's distributed VAX root has it. */
static void test_sysiii_name(void) {
    const char *img = "test_matrix_name.img";
    unlink(img);
    int fd = mkfs_image(FILSYS_32V, img, 2000, NULL) == 0 ? open(img, O_RDWR) : -1;
    int made = fd >= 0 && pwrite(fd, "root", 4, 512 + 438) == 4;
    filsys_detect_t d;
    memset(&d, 0, sizeof d);
    ok("a volume name where System III keeps it: System III",
       made && filsys_survey(&d, img, 0, FILSYS_SLICE_NONE, NULL) == 0 &&
       d.edition == FILSYS_SYSIII && d.neditions == 1);
    if (fd >= 0)
        close(fd);
    unlink(img);
}

/* V1 keeps its own open and close: through a transport it must still write
 * its maps back, and the file mount must see what was written. */
static int tio_pwrite(struct filsys_edition *fs, const void *buf, size_t n, off_t off) {
    return pwrite(*(int *)fs->io_state, buf, n, off) == (ssize_t)n ? 0 : -EIO;
}
static const filsys_io_t tio_rw = { tio_read, tio_pwrite, NULL, NULL };

/* Solaris stamps fs_state so that it and fs_time add up to FSOKAY, or, on a
 * volume it has marked bad, to its negative (illumos ufs_sbwrite).  Either
 * way the volume is Solaris's and is not written. */
static void test_ufs_solaris_states(void) {
    static const struct { uint32_t state; int solaris; const char *what; } t[] = {
        { 0x7c269d38u - 1000000000u, 1, "solaris: a volume in good standing is not written" },
        { 1000000000u - 0x7c269d38u, 1, "solaris: one marked bad is not written either" },
        { 12345u, 0, "solaris: neither stamp, and it is a BSD's to write" },
    };
    const char *img = "test_matrix_sunstate.img";
    for (size_t i = 0; i < sizeof t / sizeof t[0]; i++) {
        uint8_t w[4];
        int made = mkfs_image(FILSYS_UFS1, img, 4000, NULL) == 0;
        int fd = made ? open(img, O_RDWR) : -1;
        bo_le.put32(w, 1000000000u);        /* fs_time */
        made = fd >= 0 && pwrite(fd, w, 4, 8192 + 32) == 4;
        bo_le.put32(w, t[i].state);         /* fs_state */
        made = made && pwrite(fd, w, 4, 8192 + 132) == 4;
        if (fd >= 0)
            close(fd);
        filsys_t *fs = NULL;
        int rc = made ? filsys_open(&fs, FILSYS_UFS1, img, 0, 0, 0, 0, NULL) : -1;
        ok(t[i].what, t[i].solaris ? rc == -EROFS : rc == 0);
        if (!rc)
            filsys_close(fs);
        unlink(img);
    }
    /* a log not rolled into place (fs_rolled 2) is said */
    for (uint32_t rolled = 1; rolled <= 2; rolled++) {
        uint8_t w[4];
        int made = mkfs_image(FILSYS_UFS1, img, 4000, NULL) == 0;
        int fd = made ? open(img, O_RDWR) : -1;
        const struct { off_t at; uint32_t v; } put[] = {
            { 4, rolled }, { 32, 1000000000u }, { 132, 0x7c269d38u - 1000000000u },
            { 1324, 64 },                       /* fs_logbno */
        };
        made = fd >= 0;
        for (size_t i = 0; made && i < sizeof put / sizeof put[0]; i++) {
            bo_le.put32(w, put[i].v);
            made = pwrite(fd, w, 4, 8192 + put[i].at) == 4;
        }
        uint64_t size = made ? (uint64_t)lseek(fd, 0, SEEK_END) : 0;
        filsys_detect_t det;
        const char *why = NULL;
        ok(rolled == 2 ? "solaris: a log not rolled is said"
                       : "solaris: a rolled log is not remarked",
           made && filsys_detect(&det, fd, 0, size, FILSYS_UNIX, &why) == 0 &&
           det.note && !strstr(det.note, "not rolled") == (rolled == 1));
        if (fd >= 0)
            close(fd);
        unlink(img);
    }
}

static void test_open_io_writes(int edition, const char *name) {
    int blocks = edition == FILSYS_PDP7 ? 0 : 2000;   /* the drive's own */
    const char *img = "test_matrix_openio_rw.img";
    char what[96], got[8] = "";
    int made = mkfs_image(edition, img, blocks, NULL) == 0;
    int fd = made ? open(img, O_RDWR) : -1;
    uint64_t size = fd >= 0 ? (uint64_t)lseek(fd, 0, SEEK_END) : 0;
    filsys_t *fs = NULL;
    const char *why = NULL;
    int rc = fd >= 0 ? filsys_open_io(&fs, edition, &tio_rw, &fd, size, 0, 0, 0, NULL, 0,
                                      &why) : -1;
    int wrote = !rc && filsys_create(fs, "/f", 0644, 0, 0, NULL) == 0 &&
                filsys_write(fs, "/f", "hello", 5, 0) == 5;
    if (!rc)
        wrote &= filsys_close(fs) == 0;
    snprintf(what, sizeof what, "%s: written through a transport", name);
    ok(what, wrote);
    rc = wrote ? filsys_open(&fs, edition, img, 1, 0, 0, 0, NULL) : -1;
    snprintf(what, sizeof what, "%s: the file mount reads it, and it is clean", name);
    ok(what, !rc && filsys_read(fs, "/f", got, 5, 0) == 5 && !memcmp(got, "hello", 5) &&
             filsys_check(fs) == 0);
    if (!rc)
        filsys_close(fs);
    if (fd >= 0)
        close(fd);
    unlink(img);
}

/* A PDP-7 volume's words may be packed three ways, and a two-surface dump has
 * its filesystem on the second. */
static void test_pdp7_places(void) {
    static const char *const pack[] = { "rb09", "packed18", "rim" };
    const char *img = "test_matrix_p7.img", *two = "test_matrix_p7two.img";
    for (size_t i = 0; i < 3; i++) {
        char what[96];
        const char *argv[] = { "./mkfs.filsys", "-v", "pdp7", "-P", pack[i], img, NULL };
        char out[512];
        unlink(img);
        int made = run_argv(argv, out, sizeof out) == 0;
        int fd = made ? open(img, O_RDONLY) : -1;
        uint64_t size = fd >= 0 ? (uint64_t)lseek(fd, 0, SEEK_END) : 0;
        for (int named = 0; named < 2; named++) {
            filsys_t *fs = NULL;
            const char *why = NULL;
            int rc = fd >= 0 ? filsys_open_io(&fs, named ? FILSYS_PDP7 : FILSYS_UNIX,
                                              &tio, &fd, size, 1, 0, 0, NULL, 0, &why) : -1;
            snprintf(what, sizeof what, "pdp7 %s through a transport, %s", pack[i],
                     named ? "named" : "found");
            ok(what, !rc && filsys_edition(fs) == FILSYS_PDP7 && filsys_check(fs) == 0);
            if (!rc)
                filsys_close(fs);
        }
        /* the same volume as surface 1 of a two-surface dump */
        unlink(two);
        int fd2 = open(two, O_RDWR | O_CREAT | O_TRUNC, 0666);
        uint8_t buf[4096];
        ssize_t n;
        int copied = fd >= 0 && fd2 >= 0 && ftruncate(fd2, (off_t)(2 * size)) == 0;
        for (off_t at = 0; copied && (n = pread(fd, buf, sizeof buf, at)) > 0; at += n)
            copied = pwrite(fd2, buf, (size_t)n, (off_t)size + at) == n;
        filsys_detect_t det;
        const char *why = NULL;
        snprintf(what, sizeof what, "pdp7 %s on surface 1 is found at its offset", pack[i]);
        ok(what, copied && filsys_detect(&det, fd2, size, 2 * size, FILSYS_UNIX, &why) == 0 &&
                 det.edition == FILSYS_PDP7 && det.packing && !strcmp(det.packing, pack[i]));
        if (fd2 >= 0)
            close(fd2);
        if (fd >= 0)
            close(fd);
        unlink(img);
        unlink(two);
    }
}

static void test_open_io_detects(void) {
    static char be[] = "be", le[] = "le";
    static const struct { int edition, blocks; filsys_geom_t geom; int given;
                          const char *tied; } t[] = {
        { FILSYS_V1, 2000, {0, -1, NULL}, 0, NULL },
        { FILSYS_V6, 2000, {0, -1, NULL}, 0, NULL },
        { FILSYS_V7, 2000, {0, -1, NULL}, 0, NULL },
        { FILSYS_32V, 2000, {0, -1, NULL}, 0, NULL },
        { FILSYS_BSD29, 2000, {0, -1, NULL}, 0, NULL }, { FILSYS_BSD211, 2000, {0, -1, NULL}, 0, NULL },
        { FILSYS_RETROBSD, 2000, {0, -1, NULL}, 0, NULL },
        { FILSYS_SVR2, 2000, {0, -1, NULL}, 0, NULL }, { FILSYS_SVR4, 2000, {0, -1, NULL}, 0, NULL },
        { FILSYS_V8, 2000, {4096, FILSYS_FREEMAP_BITMAP, le}, 0, NULL },
        { FILSYS_V9, 1000, {8192, FILSYS_FREEMAP_LIST, be}, 1, NULL },
        { FILSYS_V9, 1000, {8192, FILSYS_FREEMAP_LIST, le}, 1, NULL },
        { FILSYS_V9, 2000, {1024, FILSYS_FREEMAP_LIST, le}, 1, NULL },
        { FILSYS_V10, 2000, {4096, FILSYS_FREEMAP_BITMAP, le}, 1, NULL },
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
        if (rc == 0) {
            snprintf(what, sizeof what, "open through a transport, case %zu: %s", i,
                     t[i].tied ? "a tie may not be remounted to write" : "no tie");
            ok(what, !filsys_only_readonly(fs) == !t[i].tied);
            filsys_close(fs);
        }
        if (t[i].tied) {
            fs = NULL;
            why = NULL;
            snprintf(what, sizeof what, "open through a transport, case %zu: not to write", i);
            ok(what, filsys_open_io(&fs, FILSYS_UNIX, &tio, &fd, size, 0, 0, 0, NULL, 0,
                                    &why) == -EINVAL && why && strstr(why, t[i].tied));
        }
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

/* The reason filsys_detect gives, and its near misses, are text handed back
 * by pointer: each thread must read its own. */
typedef struct {
    int         fd, wrong;
    uint64_t    size;
    char        why[512], near[512];
} say_job;

static void say_once(const say_job *j, char *why, char *near) {
    filsys_detect_t det;
    const char *w = NULL;
    (void)filsys_detect(&det, j->fd, 0, j->size, FILSYS_V1, &w);
    snprintf(why, 512, "%s", w ? w : "");
    snprintf(near, 512, "%s", filsys_detect_near_misses());
}

static void *say_often(void *arg) {
    say_job *j = arg;
    char why[512], near[512];
    for (int i = 0; i < 2000; i++) {
        say_once(j, why, near);
        j->wrong += strcmp(why, j->why) || strcmp(near, j->near);
    }
    return NULL;
}

static void test_detect_threads(void) {
    static const int eds[2] = { FILSYS_V7, FILSYS_BSD29 };
    static const char *const img[2] = { "test_matrix_thr0.img", "test_matrix_thr1.img" };
    say_job job[2];
    pthread_t t[2];
    int made = 1;
    memset(job, 0, sizeof job);
    for (int k = 0; k < 2; k++) {
        made &= mkfs_image(eds[k], img[k], 2000, NULL) == 0;
        job[k].fd = open(img[k], O_RDONLY);
        job[k].size = (uint64_t)lseek(job[k].fd, 0, SEEK_END);
        say_once(&job[k], job[k].why, job[k].near);
    }
    ok("detect on two threads: made", made && job[0].why[0] &&
       strcmp(job[0].why, job[1].why) != 0);
    int started = 0;
    while (started < 2 && !pthread_create(&t[started], NULL, say_often, &job[started]))
        started++;
    for (int k = 0; k < started; k++)
        pthread_join(t[k], NULL);
    ok("detect on two threads: each its own text",
       started == 2 && !job[0].wrong && !job[1].wrong);
    for (int k = 0; k < 2; k++) {
        close(job[k].fd);
        unlink(img[k]);
    }
}

/* Readings that nothing can tell apart are all named, however many. */
static int cannot_open(void *ctx, filsys_t **out, const filsys_detect_t *c) {
    (void)ctx;
    (void)out;
    (void)c;
    return -EIO;
}

static void test_identify_names_all(void) {
    static const int eds[4] = { FILSYS_V8, FILSYS_V10, FILSYS_V9, FILSYS_BSD29 };
    filsys_detect_t c[4], det;
    char names[64];
    memset(c, 0, sizeof c);
    for (int i = 0; i < 4; i++)
        c[i].edition = eds[i];
    int rc = filsys_identify(&det, c, 4, FILSYS_UNIX, 0, cannot_open, NULL);
    ok("identify: four readings, four names",
       !rc && det.neditions == 4 &&
       filsys_detect_editions(&det, names, sizeof names) == 4 &&
       !strcmp(names, "v8|v10|v9|bsd29"));
}

/* 2.9BSD and 2.11BSD share a superblock, and only the root directory tells
 * them apart.  With it wiped the walk must still find whose the volume is:
 * fsck in the other's format would wreck it. */
static void test_bsd_root_wiped(void) {
    static const struct { int edition; const char *hint; } t[] = {
        { FILSYS_BSD29, "mount.filsys -v bsd29 " },
        { FILSYS_BSD211, "mount.filsys -v bsd211 " },
    };
    const char *img = "test_matrix_bsdroot.img";
    for (size_t i = 0; i < 2; i++) {
        uint8_t di[4], zero[1024] = { 0 };
        int made = mkfs_image(t[i].edition, img, 4000, NULL) == 0;
        int fd = made ? open(img, O_RDWR) : -1;
        /* inode 2, the second in block 2: its first block number, three
         * bytes in 2.9BSD and four in 2.11BSD */
        made = fd >= 0 && pread(fd, di, 4, 2 * 1024 + 64 + 12) == 4;
        uint32_t blk = !made ? 0 : t[i].edition == FILSYS_BSD29 ? bo_me.get24(di)
                                                           : bo_me.get32(di);
        made = made && blk && blk < 4000 &&
               pwrite(fd, zero, sizeof zero, (off_t)blk * 1024) == (ssize_t)sizeof zero;
        if (fd >= 0)
            close(fd);
        ok("2.9/2.11BSD root wiped: made", made);
        const char *argv[] = { "./findfs.filsys", img, NULL };
        char out[1024];
        ok("2.9/2.11BSD root wiped: still told apart",
           made && run_argv(argv, out, sizeof out) == 0 && strstr(out, t[i].hint));
        unlink(img);
    }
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
    test_detect_threads();
    test_identify_names_all();
    test_bsd_root_wiped();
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
    test_ufs_solaris_states();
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
    test_ufs_next_mkfs();
    test_ufs_socket_inode();
    test_survey();
    test_ufs_system_named();
    test_ufs_mount_marks();
    test_ufs_chflags();
    test_ufs_new_generations();
    test_write_times();
    test_stamp_ranges();
    test_ufs2_extattr_blocks();
    test_open_io_detects();
    test_open_io_writes(FILSYS_V1, "v1");
    test_open_io_writes(FILSYS_PDP7, "pdp7");
    test_pdp7_places();
    test_open_io_ties();
    test_stale_totals_tie();
    test_used_v7();
    test_sysiii_name();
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
            if (frc < 0)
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
        damaged_size_tests();
        retrobsd_tests();
        allocation_order_tests();
        free_error_tests();
        dir_hole_test();
        readdir_randomized();
        rename_semantics();
        dir_link_semantics();
        findfs_self_detect();
        pdp7_misdetect_tests();
        pdp7_codec_tests();
        test_confusion_matrix();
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
    if (failures) {
        printf("%d failure(s)\n", failures);
        return 1;
    }
    printf("PASS\n");
    return 0;
}
