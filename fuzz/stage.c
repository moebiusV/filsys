/* fuzz/stage.c - an input made into a disk image in a scratch file.
 *
 * A disk label is accepted only when its checksum is right, a check a fuzzer
 * almost never passes by chance; so each label magic found where a label can
 * lie has its checksum fixed up (label_fixups), and the parser behind it is
 * reached: the UNIX PC's word sum, the Sun and Solaris XOR, the 4.4BSD XOR in
 * either byte order, and DragonFly's CRC-32.
 *
 * SPDX-License-Identifier: ISC
 */
#include <config.h>
#include "stage.h"
#include "byteorder.h"

#include <fcntl.h>
#include <stdio.h>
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

int fuzz_stage(const uint8_t *data, size_t size, char path[FUZZ_PATH], uint64_t *len) {
    size_t at = 0;
    if (size >= 8 && !memcmp(data, "FZAT", 4)) {
        at = bo_get32le(data + 4) % FUZZ_VOLUME;
        data += 8;
        size -= 8;
    }
    if (size < 512)
        return -1;              /* below the smallest superblock */

    const char *dir = getenv("TMPDIR");
    if (!dir || !*dir) {
        dir = "tmp";
        (void)mkdir(dir, 0700);
    }
    int n = snprintf(path, FUZZ_PATH, "%s/filsys-fuzz-XXXXXX", dir);
    if (n < 0 || n >= FUZZ_PATH)
        return -1;
    int fd = mkstemp(path);
    if (fd < 0)
        return -1;
    uint8_t *buf = malloc(size);
    if (!buf) {
        close(fd);
        unlink(path);
        return -1;
    }
    memcpy(buf, data, size);
    if (!at)
        label_fixups(buf, size);
    uint64_t end = (uint64_t)at + size;
    int bad = pwrite(fd, buf, size, (off_t)at) != (ssize_t)size;
    free(buf);
    if (!(size & 1) && end < FUZZ_VOLUME) {
        end = FUZZ_VOLUME;
        bad |= ftruncate(fd, (off_t)end) != 0;
    }
    if (close(fd) != 0 || bad) {
        unlink(path);
        return -1;
    }
    *len = end;
    return 0;
}
