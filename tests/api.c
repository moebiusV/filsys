/* api.c - a program that uses the library through filsys.h alone: it makes a
 * labelled disk and a volume in it, identifies it, writes to it, checks it and
 * reads it back.  Run by make check in the tree and, by
 * tools/check-installed.sh, against what make install puts down.
 *
 * SPDX-License-Identifier: ISC
 */
#include <filsys.h>

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int bad;

static void ok(const char *what, int cond) {
    printf("%s %s\n", cond ? "ok  " : "FAIL", what);
    if (!cond)
        bad = 1;
}

static int set(filsys_opts_t *o, const char *name, const char *value) {
    return filsys_opts_set(o, name, value) == 0;
}

static void volume(const char *img) {
    const char *why = NULL;
    filsys_opts_t *o = filsys_opts_new();
    ok("options: a new set", o != NULL);
    if (!o)
        return;
    ok("options: an unknown name is refused",
       filsys_opts_set(o, "sliec", "0") == -EINVAL &&
       filsys_opts_set(o, "slice", "99") == -EINVAL &&
       filsys_opts_set(o, "edition", "v99") == -EINVAL);
    ok("make: no edition is refused", filsys_make(img, 2000, o, &why) == -EINVAL && why);
    ok("make: a v7 volume", set(o, "edition", "v7") &&
       filsys_make(img, 2000, o, &why) == 0);
    struct stat st;
    ok("make: the file is its size", stat(img, &st) == 0 && st.st_size == 2000 * 512);
    filsys_opts_free(o);

    filsys_id_t *id = NULL;
    ok("identify: found", filsys_id_open(&id, img, NULL, &why) == 0);
    if (!id)
        return;
    ok("identify: v7 among the editions",
       strstr(filsys_id_editions(id), "v7") != NULL && !filsys_id_unsafe(id, 0));
    filsys_id_close(id);

    o = filsys_opts_new();
    if (!o || !set(o, "edition", "v7"))
        return;
    id = NULL;
    filsys_t *fs = NULL;
    uint32_t ino = 0;
    ok("identify: mounted to write",
       filsys_id_open(&id, img, o, &why) == 0 &&
       filsys_id_mount(&fs, id, 0, 0, 0, &why) == 0);
    if (fs) {
        ok("volume: a file written", filsys_create(fs, "/f", 0644, 0, 0, &ino) == 0 &&
           filsys_write(fs, "/f", "filsys", 6, 0) == 6);
        ok("volume: checks clean", filsys_check(fs) == 0);
        ok("volume: closed", filsys_close(fs) == 0);
        fs = NULL;
        char back[8];
        ok("volume: read back",
           filsys_id_mount(&fs, id, 1, 0, 0, &why) == 0 &&
           filsys_read(fs, "/f", back, sizeof back, 0) == 6 && !memcmp(back, "filsys", 6));
        if (fs)
            filsys_close(fs);
    }
    filsys_id_close(id);
    filsys_opts_free(o);
}

static void disk(const char *img) {
    const char *why = NULL;
    FILE *f = fopen(img, "wb");
    int sized = f && fseek(f, 16000L * 512 - 1, SEEK_SET) == 0 && fputc(0, f) == 0;
    if (f && fclose(f))
        sized = 0;
    ok("disk: an image", sized);

    filsys_disk_t *d = NULL;
    ok("disk: an unknown kind is refused",
       filsys_disk_new(&d, "none", &why) == -EINVAL && !d);
    ok("disk: a new label", filsys_disk_new(&d, "mbr", &why) == 0);
    if (!d)
        return;
    ok("disk: a slice in it", filsys_disk_set_slice(d, 1, 2048, 8000, 0x81) == 0 &&
       filsys_disk_write(d, img, &why) == 0);
    filsys_disk_close(d);
    d = NULL;
    uint64_t start = 0, sectors = 0;
    int type = 0;
    ok("disk: read back",
       filsys_disk_read(&d, img, NULL, &why) == 0 && !strcmp(filsys_disk_kind(d), "mbr") &&
       filsys_disk_slice(d, 1, &start, &sectors, &type) == 1 &&
       start == 2048 && sectors == 8000 && type == 0x81 &&
       !filsys_disk_slice(d, 2, NULL, NULL, NULL));
    filsys_disk_close(d);

    filsys_opts_t *o = filsys_opts_new();
    if (!o)
        return;
    filsys_id_t *id = NULL;
    ok("disk: a volume in the slice",
       set(o, "edition", "v7") && set(o, "slice", "1") &&
       filsys_make(img, 0, o, &why) == 0 &&
       filsys_id_open(&id, img, o, &why) == 0 && filsys_id_edition(id) == FILSYS_V7);
    filsys_id_close(id);
    filsys_opts_free(o);
}

int main(void) {
    const char *img = "test_api.img";
    unlink(img);
    volume(img);
    unlink(img);
    disk(img);
    unlink(img);
    puts(bad ? "FAIL" : "PASS");
    return bad;
}
