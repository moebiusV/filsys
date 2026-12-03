/* fuzz/filsys-fuzz.c - libFuzzer harness for the filsys read path.
 *
 * Feed an arbitrary byte buffer to the same code that parses an untrusted disk
 * image -- the entry points a hostile filesystem reaches first:
 *
 *   filsys_detect()      autodetect across every edition (findfs's probe), then
 *   filsys_open_arch()   parse the superblock for the detected edition, then
 *   filsys_invariants()  the full integrity walk (icheck+dcheck, read-only,
 *                        no output -- the same walk filsys_check drives),
 *   filsys_label_pick()  the disk-label parsers (label.c), then the same
 *                        detect/open/walk through the chosen slice.
 *
 * A UNIX PC label is accepted only when its 32-bit word sum is 0xffffffff, a
 * check a fuzzer almost never passes by chance; an input that starts with the
 * label magic has its checksum word fixed up so the parser behind it is reached.
 *
 * Most corpus bytes are rejected by filsys_detect; that is the point.  The
 * harness proves none of the parsers crash, hang, or read/write out of bounds
 * on arbitrary input -- the class the README's ASan/UBSan note describes.  It
 * is a development/corpus tool, not a shipped program: build with clang's
 * libFuzzer via `./configure --enable-fuzzing && make filsys-fuzz`, then
 * `./filsys-fuzz -max_total_time=60`.
 *
 * SPDX-License-Identifier: ISC
 */
#include <config.h>
#include "filsys.h"
#include "filsys_ops.h"        /* filsys_invariants (internal, quiet walk) */

#include <fcntl.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (size < 512)
        return 0;               /* below the smallest superblock */

    /* The library reads by path/fd, so stage the input in a scratch file. */
    char tmpl[] = "/tmp/filsys-fuzz-XXXXXX";
    int fd = mkstemp(tmpl);
    if (fd < 0)
        return 0;
    uint8_t *buf = malloc(size);
    if (!buf) {
        close(fd);
        unlink(tmpl);
        return 0;
    }
    memcpy(buf, data, size);
    if (buf[0] == 'U' && buf[1] == 'Q' && buf[2] == 'V' && buf[3] == 'Q') {
        uint32_t sum = 0;
        buf[4] = buf[5] = buf[6] = buf[7] = 0;
        for (size_t i = 0; i < 512; i += 4)
            sum += (uint32_t)buf[i] << 24 | (uint32_t)buf[i + 1] << 16 |
                   (uint32_t)buf[i + 2] << 8 | buf[i + 3];
        sum = 0xffffffffu - sum;
        buf[4] = (uint8_t)(sum >> 24); buf[5] = (uint8_t)(sum >> 16);
        buf[6] = (uint8_t)(sum >> 8);  buf[7] = (uint8_t)sum;
    }
    size_t off = 0;
    while (off < size) {
        ssize_t n = write(fd, buf + off, size - off);
        if (n <= 0)
            break;
        off += (size_t)n;
    }
    close(fd);
    free(buf);

    int rfd = open(tmpl, O_RDONLY);
    if (rfd >= 0) {
        filsys_detect_t det;
        const char *why = NULL;
        if (filsys_detect(&det, rfd, 0, (uint64_t)size, FILSYS_UNIX, &why) == 0) {
            filsys_geom_t geom = { det.blocksize, det.freemap, det.byteorder };
            filsys_t *fs = NULL;
            const char *errmsg = NULL;
            /* readonly + no_lock: the fuzzer is the only process here. */
            if (filsys_open_arch(&fs, det.edition, tmpl, 1, 0, 0, 0,
                                 det.packing, NULL, 0, &geom, 1, &errmsg) == 0) {
                filsys_check_t rep;
                (void)filsys_invariants(fs, &rep);
                filsys_close(fs);
            }
        }
        int slice = FILSYS_SLICE_NONE;
        if (filsys_label_pick(rfd, FILSYS_UNIX, &slice, &why) == 0 &&
            slice != FILSYS_SLICE_NONE &&
            filsys_detect_slice(&det, rfd, 0, (uint64_t)size, slice, FILSYS_UNIX,
                                &why) == 0) {
            filsys_geom_t geom = { det.blocksize, det.freemap, det.byteorder };
            filsys_t *fs = NULL;
            const char *errmsg = NULL;
            if (filsys_open_disk(&fs, det.edition, tmpl, 1, 0, 0, 0, det.packing,
                                 NULL, 0, &geom, 1, &errmsg, slice) == 0) {
                filsys_check_t rep;
                (void)filsys_invariants(fs, &rep);
                filsys_close(fs);
            }
        }
        close(rfd);
    }
    unlink(tmpl);
    return 0;
}
