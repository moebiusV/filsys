/* fuzz/filsys-fuzz.c - libFuzzer harness for the filsys read path.
 *
 * Feed an arbitrary byte buffer to the same code that parses an untrusted disk
 * image -- the entry points a hostile filesystem reaches first:
 *
 *   filsys_detect()      autodetect across every edition (findfs's probe), then
 *   filsys_open_arch()   parse the superblock for the detected edition, then
 *   a walk of the tree   directories, files, holes and links, as extract and a
 *                        mount read them, and
 *   filsys_invariants()  the full integrity walk (icheck+dcheck, read-only,
 *                        no output -- the same walk filsys_check drives),
 *   filsys_label_pick()  the disk-label parsers (label.c), then the same
 *                        detect/open/walk through the chosen slice.
 *
 * The input is made into an image by fuzz/stage.c.  filsys-fuzz-write.c is the
 * same for the write path; filsys-fuzz-seeds.c makes a corpus for both.
 *
 * The harness proves none of the parsers crash, hang, or read/write out of
 * bounds on arbitrary input -- the class the README's ASan/UBSan note
 * describes.  It is a development tool, not a shipped program: build with
 * clang's libFuzzer via `./configure --enable-fuzzing`, then `make fuzz`.
 *
 * SPDX-License-Identifier: ISC
 */
#include <config.h>
#include "stage.h"
#include "filsys_ops.h"        /* filsys_invariants (internal, quiet walk) */

#include <fcntl.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* The tree below directory `ino`, a bounded number of names in all. */
static void walk(filsys_t *fs, uint32_t ino, int depth, int *left) {
    filsys_iter_t it;
    if (filsys_dir_seek(fs, ino, 0, &it))
        return;
    uint32_t child;
    const char *name;
    uint16_t len;
    uint64_t next;
    while (*left > 0 && filsys_dir_next(&it, &child, &name, &len, &next) == 1) {
        --*left;
        if ((len == 1 && name[0] == '.') || (len == 2 && !memcmp(name, "..", 2)))
            continue;
        filsys_stat_t st;
        if (filsys_stat_ino(fs, child, &st))
            continue;
        char buf[1024];
        if (S_ISDIR(st.mode)) {
            if (depth < 4)
                walk(fs, child, depth + 1, left);
        } else if (S_ISLNK(st.mode)) {
            (void)filsys_readlink_ino(fs, child, buf, sizeof buf);
        } else if (S_ISREG(st.mode)) {
            off_t off = 0;
            for (int step = 0; step < 8 && (uint64_t)off < st.size; step++) {
                uint64_t paddr, plen;
                int type;
                (void)filsys_bmap_ino(fs, child, (uint64_t)off, 1 << 16,
                                      &paddr, &plen, &type);
                (void)filsys_read_ino(fs, child, buf, sizeof buf, off);
                off_t data = off + (off_t)sizeof buf;
                (void)filsys_next_data(fs, child, data, &data);
                if (data <= off)
                    break;
                off = data;
            }
            if (st.size > 0)
                (void)filsys_read_ino(fs, child, buf, 1, st.size - 1);
        }
    }
    filsys_dir_release(&it);
}

static void look(filsys_t *fs) {
    filsys_statfs_t sf;
    (void)filsys_statfs(fs, &sf);
    int left = 256;
    walk(fs, filsys_rootino(fs), 0, &left);
    filsys_check_t rep;
    (void)filsys_invariants(fs, &rep);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    char path[FUZZ_PATH];
    uint64_t len;
    if (fuzz_stage(data, size, path, &len))
        return 0;

    int rfd = open(path, O_RDONLY);
    if (rfd >= 0) {
        filsys_detect_t det;
        const char *why = NULL;
        if (filsys_detect(&det, rfd, 0, len, FILSYS_UNIX, &why) == 0) {
            filsys_geom_t geom = { det.blocksize, det.freemap, (char *)det.byteorder };
            filsys_t *fs = NULL;
            const char *errmsg = NULL;
            /* readonly + no_lock: the fuzzer is the only process here. */
            if (filsys_open_arch(&fs, det.edition, path, 1, 0, 0, 0,
                                 det.packing, det.arch, 0, &geom, 1, &errmsg) == 0) {
                look(fs);
                filsys_close(fs);
            }
        }
        int slice = FILSYS_SLICE_NONE;
        if (filsys_label_pick(rfd, NULL, FILSYS_UNIX, &slice, &why) == 0 &&
            slice != FILSYS_SLICE_NONE &&
            filsys_detect_slice(&det, rfd, 0, len, slice, NULL, FILSYS_UNIX,
                                &why) == 0) {
            filsys_geom_t geom = { det.blocksize, det.freemap, (char *)det.byteorder };
            filsys_t *fs = NULL;
            const char *errmsg = NULL;
            if (filsys_open_disk(&fs, det.edition, path, 1, 0, 0, 0, det.packing,
                                 det.arch, 0, &geom, 1, &errmsg, slice, NULL) == 0) {
                look(fs);
                filsys_close(fs);
            }
        }
        close(rfd);
    }
    unlink(path);
    return 0;
}
