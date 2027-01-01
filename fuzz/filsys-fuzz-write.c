/* fuzz/filsys-fuzz-write.c - libFuzzer harness for the filsys write path.
 *
 * The input is 64 bytes of operations, four each, and then an image as
 * fuzz/stage.c takes it.  A volume that can be opened for writing, whole or
 * through a disk label's slice, has the operations done to it, on names that
 * mostly exist in the seed corpus, and is then walked by filsys_invariants.
 * A whole-disk volume is also repaired as fsck.filsys repairs it, before the
 * operations or after them as the first byte says.  Nothing need succeed;
 * nothing may crash, hang or reach out of bounds.
 *
 * SPDX-License-Identifier: ISC
 */
#include <config.h>
#include "stage.h"
#include "filsys_ops.h"

#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

enum { NOPS = 16, OPBYTES = 4, IOBYTES = 3 << 16 };

static const char *const names[] = {
    "/d", "/d/f", "/big", "/small", "/hard", "/sym", "/dev", "/new",
    "/d/new", "/d/d2", "/d/d2/f", "/a-name-as-long-as-fourteen-or-more",
};
enum { NNAMES = sizeof names / sizeof names[0] };

static void run(filsys_t *fs, const uint8_t *op) {
    static uint8_t io[IOBYTES];
    const char *a = names[op[1] % NNAMES], *b = names[op[2] % NNAMES];
    uint32_t ino = 0;
    filsys_stat_t st;
    long bs = 512;
    if (!filsys_stat_ino(fs, filsys_rootino(fs), &st) && st.blksize &&
        st.blksize <= 1 << 16)
        bs = (long)st.blksize;
    const off_t offs[] = { 0, 1, 511, bs - 1, bs, 10 * bs, 12 * bs + 1,
                           140 * bs, 20000 * bs, -1 };
    const size_t lens[] = { 0, 1, 13, 512, (size_t)bs, (size_t)bs + 1,
                            3 * (size_t)bs };
    off_t off = offs[op[3] % (sizeof offs / sizeof offs[0])];
    size_t len = lens[op[2] % (sizeof lens / sizeof lens[0])];

    const int64_t tv[2] = { op[2], (int64_t)op[3] << 30 };
    filsys_statfs_t sf;

    switch (op[0] % 18) {
    case 0:  (void)filsys_create(fs, a, 0644, 0, 0, &ino); break;
    case 1:  memset(io, op[2], len);
             (void)filsys_write(fs, a, io, len, off); break;
    case 2:  (void)filsys_truncate(fs, a, off); break;
    case 3:  (void)filsys_mkdir(fs, a, 0755, 0, 0); break;
    case 4:  (void)filsys_rmdir(fs, a); break;
    case 5:  (void)filsys_unlink(fs, a, 0); break;
    case 6:  (void)filsys_rename(fs, a, b, 0, 0); break;
    case 7:  (void)filsys_link(fs, a, b); break;
    case 8:  (void)filsys_symlink(fs, b, a); break;
    case 9:  (void)filsys_mknod(fs, a, S_IFCHR | 0600, 0x0102, 0, 0); break;
    case 10: (void)filsys_read(fs, a, io, len, off); break;
    case 11: if (!filsys_lookup(fs, a, &ino, NULL)) {
                 off_t next;
                 (void)filsys_next_data(fs, ino, off, &next);
             }
             break;
    case 12: (void)filsys_chmod(fs, a, 0600); break;
    case 14: (void)filsys_chown(fs, a, op[2], op[3] << 12); break;
    case 15: (void)filsys_utimens(fs, a, tv); break;
    case 16: (void)filsys_statfs(fs, &sf); break;
    case 17: (void)filsys_sync(fs); break;
    default: (void)filsys_unlink(fs, a, 1); break;
    }
}

/* What fsck.filsys does to a whole-disk volume, answering yes. */
static void repair(const filsys_detect_t *det, const char *path, uint8_t how) {
    filsys_edition_t fs = {0};
    fs.desc = filsys_getformat(det->edition);
    filsys_geom_t geom = { det->blocksize, det->freemap, (char *)det->byteorder };
    const char *errmsg = NULL;
    if (!fs.desc.ops || fs.desc.nocheck ||
        (fs.desc.sb_decode && filsys_apply_geom(&fs.desc, det->edition, &geom, &errmsg)) ||
        ((fs.desc.magic || det->arch) &&
         filsys_resolve_byteorder(&fs.desc, path, 0, det->arch, 0, &errmsg, NULL) < 0))
        return;
    if (fs.desc.is_ufs)
        fs.desc.repair = 1;
    if (filsys_fl_alloc(&fs, &fs.desc))
        return;
    if (fs.desc.ops->open(&fs, path, 0, &fs.desc, 0) < 0) {
        filsys_fl_free(&fs);
        return;
    }
    int mode = FILSYS_CK_FORCE | FILSYS_CK_QUIET;
    mode |= how & 1 ? FILSYS_CK_PREEN : FILSYS_CK_YES;
    if ((how & 6) == 2)
        mode |= FILSYS_CK_SALVAGE;
    filsys_check_t rep;
    if ((how & 6) == 4 && !fs.desc.no_resolve_dups)
        (void)filsys_resolve_dups(&fs);
    (void)filsys_check_common(&fs.desc, &fs, &rep, mode);
    (void)fs.desc.ops->close(&fs);
    filsys_fl_free(&fs);
}

static void operate(filsys_t *fs, const uint8_t *data) {
    for (int i = 0; i < NOPS; i++)
        run(fs, data + i * OPBYTES);
    filsys_check_t rep;
    (void)filsys_invariants(fs, &rep);
    filsys_close(fs);
}

/* A repair says what it does. */
int LLVMFuzzerInitialize(int *argc, char ***argv) {
    (void)argc;
    (void)argv;
    return freopen("/dev/null", "w", stdout) ? 0 : -1;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    char path[FUZZ_PATH];
    uint64_t len;
    if (size < NOPS * OPBYTES ||
        fuzz_stage(data + NOPS * OPBYTES, size - NOPS * OPBYTES, path, &len))
        return 0;

    int rfd = open(path, O_RDONLY);
    if (rfd >= 0) {
        filsys_detect_t det;
        const char *why = NULL;
        if (filsys_detect(&det, rfd, 0, len, FILSYS_UNIX, &why) == 0) {
            filsys_geom_t geom = { det.blocksize, det.freemap, (char *)det.byteorder };
            filsys_t *fs = NULL;
            const char *errmsg = NULL;
            uint8_t how = data[NOPS * OPBYTES - 1];
            if (!(data[0] & 0x80))
                repair(&det, path, how);
            if (filsys_open_arch(&fs, det.edition, path, 0, 0, 0, 0, det.packing,
                                 det.arch, 0, &geom, 1, &errmsg) == 0)
                operate(fs, data);
            if (data[0] & 0x80)
                repair(&det, path, how);
        }
        int slice = FILSYS_SLICE_NONE;
        if (filsys_label_pick(rfd, NULL, FILSYS_UNIX, &slice, &why) == 0 &&
            slice != FILSYS_SLICE_NONE &&
            filsys_detect_slice(&det, rfd, 0, len, slice, NULL, FILSYS_UNIX,
                                &why) == 0) {
            filsys_geom_t geom = { det.blocksize, det.freemap, (char *)det.byteorder };
            filsys_t *fs = NULL;
            const char *errmsg = NULL;
            if (filsys_open_disk(&fs, det.edition, path, 0, 0, 0, 0, det.packing,
                                 det.arch, 0, &geom, 1, &errmsg, slice, NULL) == 0)
                operate(fs, data);
        }
        close(rfd);
    }
    unlink(path);
    return 0;
}
