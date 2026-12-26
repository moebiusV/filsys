/* test_oracle.c - the external oracle: mutate a V7 image with a hard-linked
 * directory, boot it on simh, and require the *historical* icheck/dcheck to
 * report a clean filesystem.
 *
 * Historical Unix let the superuser hard-link a directory, so a directory can
 * carry several names and a subdirectory's ".." is one more link.  The library's
 * own fsck can only check against filsys's own model; the point of this test is
 * to check against the real thing: the V7 tools running under simh on the very
 * image filsys just wrote.
 *
 * The image is the pcollinson V7 RP06 disk (rp06-0.disk, ./fetch.sh), whose
 * free list is broken as distributed (restor never rebuilds it).  fsck.filsys
 * -s repairs that first, so the mutation allocates from a clean free list and
 * icheck's block accounting is meaningful, not inherited noise.
 *
 * This test is opt-in (--enable-oracle-tests): it needs rp06-0.disk, the
 * `prebsd` driver (a sibling repo; point PREBSD at its binary), and the `pdp11`
 * simh executable.  When enabled it *fails* -- rather than skips -- if any of
 * those is missing, so an explicitly-enabled run cannot pass silently.
 *
 * SPDX-License-Identifier: ISC
 */
#include <config.h>
#include "filsys.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static int failures;

static void ok(const char *what, int cond) {
    printf("%s %s\n", cond ? "ok  " : "FAIL", what);
    if (!cond)
        failures++;
}

/* Run argv[0], no shell, its stdout and stderr into `out` (up to outsz-1
 * bytes, the rest read and dropped).  Returns the exit status, or -1. */
static int run(const char *const argv[], char *out, size_t outsz) {
    int fd[2], st = 0;
    out[0] = '\0';
    if (pipe(fd))
        return -1;
    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0) {
        dup2(fd[1], STDOUT_FILENO);
        dup2(fd[1], STDERR_FILENO);
        close(fd[0]);
        close(fd[1]);
        execvp(argv[0], (char *const *)argv);
        _exit(127);
    }
    close(fd[1]);
    size_t n = 0;
    char drop[64];
    for (;;) {
        ssize_t got = n + 1 < outsz ? read(fd[0], out + n, outsz - 1 - n)
                                    : read(fd[0], drop, sizeof drop);
        if (got <= 0 && !(got < 0 && errno == EINTR))
            break;
        if (got > 0 && n + 1 < outsz)
            n += (size_t)got;
    }
    out[n] = '\0';
    close(fd[0]);
    if (pid < 0 || waitpid(pid, &st, 0) != pid || !WIFEXITED(st))
        return -1;
    return WEXITSTATUS(st);
}

static int copy_file(const char *from, const char *to) {
    FILE *in = fopen(from, "rb"), *out = in ? fopen(to, "wb") : NULL;
    char *buf = malloc(1 << 16);
    size_t n;
    int good = out && buf;
    while (good && (n = fread(buf, 1, 1 << 16, in)) > 0)
        good = fwrite(buf, 1, n, out) == n;
    good = good && !ferror(in);
    if (out && fclose(out))
        good = 0;
    if (in)
        fclose(in);
    free(buf);
    return good ? 0 : -1;
}

/* Is there an executable `name` in a directory of $PATH? */
static int on_path(const char *name) {
    const char *p = getenv("PATH");
    char *file = malloc(4096);
    int found = 0;
    while (file && p && *p && !found) {
        size_t n = strcspn(p, ":");
        int len = snprintf(file, 4096, "%.*s/%s", (int)n, n ? p : ".", name);
        found = len > 0 && len < 4096 && access(file, X_OK) == 0;
        p += n + (p[n] == ':');
    }
    free(file);
    return found;
}

/* icheck's summary "missing <n>"; clean means n == 0. */
static int missing_is_zero(const char *out) {
    const char *p = strstr(out, "missing");
    if (!p)
        return 0;
    p += 7;
    while (*p == ' ' || *p == '\t')
        p++;
    return *p == '0' && (p[1] < '0' || p[1] > '9');
}

/* The mutation.  /oracle ends up with nlink 4 -- "." (self), "/oracle" (the
 * root entry), "/oracle/renamed"'s "..", and "/oracle-link" (the hard link) --
 * which real V7's dcheck must agree with.  The cycle (linking /oracle into its
 * own subtree) must be refused.  Returns 0 on success. */
static int mutate(const char *img) {
    filsys_t *fs;
    if (filsys_open(&fs, FILSYS_V7, img, 0, 0, 0, 0, NULL))
        return -1;
    int rc = 0;
    if (filsys_mkdir(fs, "/oracle", 0755, 0, 0) ||
        filsys_mkdir(fs, "/oracle/sub", 0755, 0, 0) ||
        filsys_create(fs, "/oracle/file", 0644, 0, 0, NULL)) {
        rc = -1; goto out;
    }
    static const char msg[] = "hello from filsys\n";
    if (filsys_write(fs, "/oracle/file", msg, sizeof msg - 1, 0) !=
        (int)(sizeof msg - 1)) {
        rc = -1; goto out;
    }
    if (filsys_link(fs, "/oracle", "/oracle-link") ||          /* dir hard-link */
        filsys_rename(fs, "/oracle/sub", "/oracle/renamed", 0, 0) ||
        filsys_link(fs, "/oracle", "/oracle/renamed/loop") != -EINVAL) {
        rc = -1; goto out;                                     /* cycle refused */
    }
out:
    filsys_close(fs);
    return rc;
}

int main(void)
{
    const char *prebsd = getenv("PREBSD");
    if (!prebsd || !*prebsd)
        prebsd = "../prebsd/prebsd";
    if (access(prebsd, X_OK) != 0) {
        printf("FAIL prebsd driver not found at %s (set PREBSD=... or check out "
               "../prebsd)\n", prebsd);
        return 1;
    }
    if (access("rp06-0.disk", F_OK) != 0) {
        printf("FAIL rp06-0.disk absent (run ./fetch.sh)\n");
        return 1;
    }
    if (!on_path("pdp11") && !getenv("SIMH")) {   /* as prebsd looks */
        printf("FAIL pdp11 (simh) not found on PATH and $SIMH unset\n");
        return 1;
    }

    enum { PATHSZ = 4096, OUTSZ = 1 << 20 };
    char *img = malloc(PATHSZ), *ini = malloc(PATHSZ), *out = malloc(OUTSZ);
    char *prebsd_abs = realpath(prebsd, NULL);
    if (!img || !ini || !out) {
        perror("malloc");
        return 1;
    }
    /* In the build directory, an RP06 image being no thing for a RAM /tmp;
     * by its whole name, prebsd changing directory. */
    char *tmp = malloc(PATHSZ), *here = getcwd(NULL, 0);
    if (!tmp || !here ||
        snprintf(tmp, PATHSZ, "%s/filsys-oracle-XXXXXX", here) >= PATHSZ ||
        !mkdtemp(tmp)) {
        perror("mkdtemp");
        return 1;
    }
    free(here);
    snprintf(img, PATHSZ, "%s/rp06-0.disk", tmp);
    snprintf(ini, PATHSZ, "%s/oracle.ini", tmp);

    ok("copy pristine image", copy_file("rp06-0.disk", img) == 0);

    const char *repair[] = { "./fsck.filsys", "-f", "-v", "v7", "-s", img, NULL };
    ok("repair free list (fsck -s)", run(repair, out, OUTSZ) == 0);

    ok("mutate (hard-linked dir, rename, refused cycle)", mutate(img) == 0);

    /* simh ini pointing at the mutated image, on a non-default console port */
    FILE *f = fopen(ini, "w");
    if (!f) {
        perror("fopen ini");
        return 1;
    }
    fprintf(f, "set cpu 11/70\nset cpu 2M\nset cpu idle\n"
               "set rp0 rp06\natt rp0 rp06-0.disk\n"
               "set console telnet=10047\nboot rp0\n");
    fclose(f);

    /* boot the mutated image and run the historical icheck + dcheck */
    const char *boot[] = { "timeout", "300", prebsd_abs ? prebsd_abs : prebsd, ini,
                           "icheck /dev/rp0; dcheck /dev/rp0", NULL };
    int ran = run(boot, out, OUTSZ) >= 0;
    ok("boot under simh and run icheck+dcheck", ran);

    ok("icheck: no missing blocks", missing_is_zero(out));
    ok("icheck: no duplicate blocks", strstr(out, "dup") == NULL);
    ok("dcheck: no link-count errors", strstr(out, "link cnt") == NULL);

    unlink(img);
    unlink(ini);
    if (rmdir(tmp))
        printf("left %s: it holds more than the image and the ini\n", tmp);

    if (failures) {
        /* dump the relevant tail so a failure is diagnosable */
        const char *c = strstr(out, "/dev/rp0:");
        printf("\n--- oracle console (icheck/dcheck) ---\n%s\n",
               c ? c : out);
        printf("%d failure(s)\n", failures);
        return 1;
    }
    free(tmp);
    free(img);
    free(ini);
    free(out);
    free(prebsd_abs);
    printf("PASS\n");
    return 0;
}
