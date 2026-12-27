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
 * A disk label is accepted only when its checksum is right, a check a fuzzer
 * almost never passes by chance; so each label magic found where a label can
 * lie has its checksum fixed up (label_fixups), and the parser behind it is
 * reached: the UNIX PC's word sum, the Sun and Solaris XOR, the 4.4BSD XOR in
 * either byte order, and DragonFly's CRC-32.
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
#include "byteorder.h"

#include <fcntl.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static uint16_t xor16(const uint8_t *p, size_t n, int big) {
    uint16_t x = 0;
    for (size_t i = 0; i + 1 < n; i += 2)
        x ^= big ? bo_get16be(p + i) : bo_get16le(p + i);
    return x;
}

static void put16(uint8_t *p, int big, uint16_t v) {
    if (big)
        bo_put16be(p, v);
    else
        bo_put16le(p, v);
}

static uint32_t crc32_iso(const uint8_t *p, size_t n) {
    uint32_t c = 0xffffffffu;
    while (n--) {
        c ^= *p++;
        for (int k = 0; k < 8; k++)
            c = c & 1 ? (c >> 1) ^ 0xedb88320u : c >> 1;
    }
    return c ^ 0xffffffffu;
}

/* A 4.4BSD disklabel at b (both magics): its checksum fixed. */
static void fix_bsd(uint8_t *b, size_t room) {
    for (int big = 0; big < 2; big++) {
        uint32_t m = big ? bo_get32be(b) : bo_get32le(b);
        if (room < 148 || m != 0x82564557u ||
            (big ? bo_get32be(b + 132) : bo_get32le(b + 132)) != m)
            continue;
        unsigned np = big ? bo_get16be(b + 138) : bo_get16le(b + 138);
        if (np > 22 || 148 + 16 * np > room)
            return;
        put16(b + 136, big, 0);
        put16(b + 136, big, xor16(b, 148 + 16 * np, big));
        return;
    }
}

/* The labels that lie in an MBR partition (at its sector 1, or byte 512). */
static void fix_in_part(uint8_t *buf, size_t size, uint64_t base) {
    if (base > size / 512 || (base + 1) * 512 + 512 > size)
        return;
    uint8_t *s = buf + (base + 1) * 512;
    fix_bsd(s, 512);
    if (bo_get32le(s + 12) == 0x600DDEEEu && bo_get16le(s + 508) == 0xDABE) {
        bo_put16le(s + 510, 0);
        bo_put16le(s + 510, xor16(s, 512, 0));
    }
    if (bo_get32le(s) == 0xc4464c59u && base * 512 + 712 + 64 * 16 <= size) {
        uint32_t np = bo_get32le(s + 12);
        if (np <= 16) {
            bo_put32le(s + 4, 0);
            bo_put32le(s + 4, crc32_iso(s, 200 + 64 * np));
        }
    }
}

static void label_fixups(uint8_t *buf, size_t size) {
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
    if (bo_get16be(buf + 508) == 0xDABE) {          /* Sun SMI */
        bo_put16be(buf + 510, 0);
        bo_put16be(buf + 510, xor16(buf, 512, 1));
    }
    for (size_t o = 0; o + 148 <= size && o < 16 * 512; o += 4)   /* bare BSD */
        fix_bsd(buf + o, size - o);
    fix_in_part(buf, size, 0);                     /* a bare disklabel64 */
    if (bo_get16le(buf + 510) == 0xAA55)
        for (int i = 0; i < 4; i++)
            fix_in_part(buf, size, bo_get32le(buf + 446 + 16 * i + 8));
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (size < 512)
        return 0;               /* below the smallest superblock */

    /* The library reads by path/fd, so stage the input in a scratch file. */
    char tmpl[1024];
    const char *dir = getenv("TMPDIR");
    if (!dir || !*dir) {
        dir = "tmp";
        (void)mkdir(dir, 0700);
    }
    int len = snprintf(tmpl, sizeof tmpl, "%s/filsys-fuzz-XXXXXX", dir);
    if (len < 0 || (size_t)len >= sizeof tmpl)
        return 0;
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
    label_fixups(buf, size);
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
        if (filsys_label_pick(rfd, NULL, FILSYS_UNIX, &slice, &why) == 0 &&
            slice != FILSYS_SLICE_NONE &&
            filsys_detect_slice(&det, rfd, 0, (uint64_t)size, slice, NULL, FILSYS_UNIX,
                                &why) == 0) {
            filsys_geom_t geom = { det.blocksize, det.freemap, det.byteorder };
            filsys_t *fs = NULL;
            const char *errmsg = NULL;
            if (filsys_open_disk(&fs, det.edition, tmpl, 1, 0, 0, 0, det.packing,
                                 NULL, 0, &geom, 1, &errmsg, slice, NULL) == 0) {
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
