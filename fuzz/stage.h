/* fuzz/stage.h - what the fuzz targets share.
 *
 * SPDX-License-Identifier: ISC */
#ifndef FILSYS_FUZZ_STAGE_H
#define FILSYS_FUZZ_STAGE_H

#include "filsys.h"

#include <stddef.h>
#include <stdint.h>

enum {
    FUZZ_VOLUME = 8 << 20,      /* an even-length input is padded to this */
    FUZZ_PATH   = 1024,
};

/* Write the input to a scratch file, as a disk image, and name it in path.
 * An input starting "FZAT" and a little-endian 32-bit offset is placed at that
 * offset, zeros before it.  An image of even length is then padded with zeros
 * to FUZZ_VOLUME, so that a seed need hold only what is not zero; an odd one
 * stays as short as it is.  Disk-label checksums are mended.  *len is the
 * file's length.  0, or -1. */
int fuzz_stage(const uint8_t *data, size_t size, char path[FUZZ_PATH], uint64_t *len);

#endif
