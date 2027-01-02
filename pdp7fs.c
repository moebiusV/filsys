/* Copyright (C) 2026 David Walther */
/* SPDX-License-Identifier: ISC */
/* pdp7fs.c - PDP-7 Unix filesystem, on-disk access layer.
 *
 * The first Unix filesystem (Bell Labs, 1969) is word-addressed: 18-bit words,
 * 64-word blocks.  This backend unpacks the SimH RB09 image (one word per
 * 4-byte little-endian slot) into 32-bit words and presents the result through
 * the byte-oriented filsys ops table -- file sizes and offsets are doubled (two
 * 7-bit ASCII characters per 18-bit word, packed in the low bits of each 9-bit
 * half) so text files read back as plain ASCII.  The mount offset points at the
 * filesystem surface: byte 0 of a bare surface image, or P7_NBLOCKS*block_bytes
 * into a full two-surface RB09 disk image.  See pdp7fs.h and pdp7-unix's
 * tools/mkfs7.
 */
#include "pdp7fs.h"
#include "filsys_ops.h"
#include "instrument.h"

#include "filsys_sys.h"

/* ---- word-level block io ------------------------------------------------ */

/* Read block `bno` (64 words) out of the image's filesystem surface.  `fs->base`
 * is the byte offset of the surface itself, so this matches every other
 * backend's "-o offset=" convention. */
static int read_words(p7fs_t *fs, filsys_bno_t bno, uint32_t *words) {
    uint8_t *raw = filsys_scratch(fs, SC_READ_WORDS_RAW, P7_MAXBLOCKBYTES);
    if (!raw)
        return -ENOMEM;
    memset(raw, 0, P7_MAXBLOCKBYTES);
    uint32_t bb = fs->desc.word->block_bytes;
    uint64_t pos = fs->base + (uint64_t)bno * bb;
    if (filsys_check_range(fs, pos, bb))
        return -EINVAL;
    if (fs->io->read(fs, raw, bb, (off_t)pos))
        return -EIO;
    for (uint32_t i = 0; i < P7_WSIZE; i++)
        words[i] = fs->desc.word->get(raw, i);
    return 0;
}

static int write_words(p7fs_t *fs, filsys_bno_t bno, const uint32_t *words) {
    uint8_t *raw = filsys_scratch(fs, SC_WRITE_WORDS_RAW, P7_MAXBLOCKBYTES);
    if (!raw)
        return -ENOMEM;
    memset(raw, 0, P7_MAXBLOCKBYTES);
    for (uint32_t i = 0; i < P7_WSIZE; i++)
        fs->desc.word->put(raw, i, words[i]);
    uint32_t bb = fs->desc.word->block_bytes;
    uint64_t pos = fs->base + (uint64_t)bno * bb;
    if (filsys_check_range(fs, pos, bb))
        return -EINVAL;
    if (fs->io->write(fs, raw, bb, (off_t)pos))
        return -EIO;
    return 0;
}

/* Persist the free-list head into block 0 word 0. */
static int super_write(p7fs_t *fs) {
    uint32_t *sb = filsys_scratch(fs, SC_PDP7FS_SUPER_WRITE_SB, P7_WSIZE * sizeof *sb);
    if (!sb)
        return -ENOMEM;
    memset(sb, 0, P7_WSIZE * sizeof *sb);
    if (read_words(fs, 0, sb))
        return -EIO;
    sb[0] = fs->freelist & P7_MAXWORD;
    if (write_words(fs, 0, sb))
        return -EIO;
    fs->fl_dirty = 0;
    return 0;
}

/* Sign-extend an 18-bit word into a signed 32-bit value. */
static int32_t sign18(uint32_t v) {
    v &= P7_MAXWORD;
    return (v & 0400000) ? (int32_t)(v - 01000000u) : (int32_t)v;
}

/* ---- word container codecs ---------------------------------------------- */

/* SimH RB09: one 18-bit word per 4-byte little-endian slot. */
static uint32_t rb09_get(const uint8_t *buf, uint32_t i) {
    return bo_get32le(buf + 4 * i) & P7_MAXWORD;
}
static void rb09_put(uint8_t *buf, uint32_t i, uint32_t v) {
    bo_put32le(buf + 4 * i, v & P7_MAXWORD);
}

/* Paper-tape RIM (mkfs7's word2three): 18 bits as three 6-bit frames, high six
 * bits first, each frame in the low six bits of a byte. */
static uint32_t rim_get(const uint8_t *buf, uint32_t i) {
    return ((uint32_t)(buf[3 * i]     & 0x3fu) << 12) |
           ((uint32_t)(buf[3 * i + 1] & 0x3fu) << 6)  |
            (uint32_t)(buf[3 * i + 2] & 0x3fu);
}
static void rim_put(uint8_t *buf, uint32_t i, uint32_t v) {
    buf[3 * i]     = (uint8_t)((v >> 12) & 0x3fu);
    buf[3 * i + 1] = (uint8_t)((v >> 6)  & 0x3fu);
    buf[3 * i + 2] = (uint8_t)(v         & 0x3fu);
}

const word_codec_t word_rb09     = { rb09_get,       rb09_put,       P7_WSIZE * 4 };
const word_codec_t word_packed18 = { bo_get18packed, bo_put18packed, P7_WSIZE * 18 / 8 };
const word_codec_t word_rim      = { rim_get,        rim_put,        P7_WSIZE * 3 };

/* The container invariant: read_words/write_words stage the container in a
 * P7_MAXBLOCKBYTES buffer and the codec loop walks a fixed P7_WSIZE, so every
 * codec's `block_bytes` must fit that buffer -- a fourth codec with a wider
 * container would smash the stack.  Pinned here, once per codec. */
_Static_assert(P7_WSIZE * 4 <= P7_MAXBLOCKBYTES, "rb09 container fits the buffer");
_Static_assert(P7_WSIZE * 18 / 8 <= P7_MAXBLOCKBYTES, "packed18 container fits the buffer");
_Static_assert(P7_WSIZE * 3 <= P7_MAXBLOCKBYTES, "RIM container fits the buffer");

const word_codec_t *filsys_word_codec_by_name(const char *name) {
    if (!name)
        return NULL;
    if (!strcmp(name, "rb09") || !strcmp(name, "simh"))
        return &word_rb09;
    if (!strcmp(name, "packed18") || !strcmp(name, "packed"))
        return &word_packed18;
    if (!strcmp(name, "rim"))
        return &word_rim;
    return NULL;
}

/* Read logical word `woff` of an inode's data (map through bmap). */
static int inode_read_word(p7fs_t *fs, p7_inode_t *ip, uint32_t woff, uint32_t *out) {
    uint32_t *words = filsys_scratch(fs, SC_INODE_READ_WORD_WORDS, P7_WSIZE * sizeof *words);
    if (!words)
        return -ENOMEM;
    memset(words, 0, P7_WSIZE * sizeof *words);
    filsys_bno_t lbn = woff / P7_WSIZE;
    uint32_t idx = woff % P7_WSIZE;
    filsys_bno_t pbn;
    if (filsys_bmap(fs, ip, lbn, 0, &pbn))
        return -EIO;
    if (pbn == 0) {
        *out = 0;
        return 0;
    }
    if (read_words(fs, pbn, words))
        return -EIO;
    *out = words[idx];
    return 0;
}

/* Write logical word `woff` of an inode's data (allocating the block if the
 * word lies in a hole). */
static int inode_write_word(p7fs_t *fs, p7_inode_t *ip, uint32_t woff, uint32_t val) {
    uint32_t *words = filsys_scratch(fs, SC_INODE_WRITE_WORD_WORDS, P7_WSIZE * sizeof *words);
    if (!words)
        return -ENOMEM;
    memset(words, 0, P7_WSIZE * sizeof *words);
    filsys_bno_t lbn = woff / P7_WSIZE;
    uint32_t idx = woff % P7_WSIZE;
    filsys_bno_t pbn;
    if (filsys_bmap(fs, ip, lbn, 1, &pbn))
        return -EIO;
    if (pbn == 0)
        return -EIO;
    if (read_words(fs, pbn, words))
        return -EIO;
    words[idx] = val;
    return write_words(fs, pbn, words);
}

/* Unpack four name words (2 chars each) into a NUL-terminated, space-trimmed
 * string of at most P7_DIRSIZ chars. */
static void unpack_name(const uint32_t *w, char *name) {
    for (int i = 0; i < 4; i++) {
        name[2 * i]     = (char)((w[i] >> 9) & 0x7f);
        name[2 * i + 1] = (char)(w[i] & 0x7f);
    }
    name[P7_DIRSIZ] = 0;
    for (int i = P7_DIRSIZ - 1; i >= 0 && name[i] == ' '; i--)
        name[i] = 0;   /* mkfs7 pads names to 8 chars with spaces */
}

/* ---- lifecycle --------------------------------------------------------- */

static int p7fs_open_with(p7fs_t *fs, const char *path, int readonly,
              const filsys_desc_t *proto, uint64_t offset,
        uint32_t *sb, uint32_t *fl) {
    if (&fs->desc != proto)
        fs->desc = *proto;   /* copy the static descriptor fields */
    fs->readonly = readonly;
    /* A bound transport (a label's slice, a kernel's mount) speaks its own
     * offsets and has its size; a file is opened here. */
    int bound = fs->io_state != NULL;
    fs->base = bound ? 0 : offset;
    int rc = 0;
    if (!bound && (rc = filsys_host_attach(fs, path, readonly)))
        return rc;

    uint32_t bb = fs->desc.word->block_bytes;
    uint64_t imgsize = fs->imgsize;
    if ((!bound && filsys_dev_size(fs->fd, &imgsize) != 0) ||
        fs->base + bb > imgsize) {
        filsys_host_detach(fs);
        filsys_io_release(fs);
        return -EINVAL;   /* image too small to hold the filesystem surface */
    }
    fs->imgsize = imgsize;

    if (read_words(fs, 0, sb)) {
        filsys_host_detach(fs);
        filsys_io_release(fs);
        return -EIO;
    }
    fs->freelist = sb[0] & P7_MAXWORD;

    /* Walk the free list once for the statfs free-block count. */
    filsys_bno_t head = fs->freelist, guard = 0;
    while (head && guard++ < P7_NBLOCKS) {
        if (read_words(fs, head, fl))
            break;
        fs->fl.tfree++;         /* the node block itself is free */
        for (int i = 1; i <= 9; i++)
            if (fl[i] != 0)
                fs->fl.tfree++;
        head = fl[0] & P7_MAXWORD;
    }
    return 0;
}

int p7fs_open(p7fs_t *fs, const char *path, int readonly,
              const filsys_desc_t *proto, uint64_t offset) {
    struct {
        uint32_t sb[P7_WSIZE];
        uint32_t fl[P7_WSIZE];
    } *b = filsys_alloc(FILSYS_AL_SCRATCH, sizeof *b, 1);
    if (!b) {
        filsys_io_release(fs);
        return -ENOMEM;
    }
    int rc = p7fs_open_with(fs, path, readonly, proto, offset, b->sb, b->fl);
    filsys_free(FILSYS_AL_SCRATCH, b, sizeof *b);
    return rc;
}

int p7fs_close(p7fs_t *fs) {
    int rc = 0;
    if (fs->fd >= 0 || fs->io_state) {   /* a file, or a bound transport */
        if (!fs->readonly)
            rc = super_write(fs);
        filsys_host_detach(fs);
    }
    filsys_io_release(fs);
    filsys_scratch_free(fs);
    return rc;
}

int p7fs_sync(p7fs_t *fs) {
    if (fs->readonly)
        return 0;
    return super_write(fs);
}

/* ---- block / inode io -------------------------------------------------- */

int p7fs_read_block(p7fs_t *fs, filsys_bno_t bno, uint8_t *buf) {
    uint32_t *words = filsys_scratch(fs, SC_P7FS_READ_BLOCK_WORDS, P7_WSIZE * sizeof *words);
    if (!words)
        return -ENOMEM;
    memset(words, 0, P7_WSIZE * sizeof *words);
    if (read_words(fs, bno, words))
        return -EIO;
    for (uint32_t i = 0; i < P7_WSIZE; i++)
        fs->desc.word->put(buf, i, words[i]);
    return 0;
}

int p7fs_write_block(p7fs_t *fs, filsys_bno_t bno, const uint8_t *buf) {
    uint32_t *words = filsys_scratch(fs, SC_P7FS_WRITE_BLOCK_WORDS, P7_WSIZE * sizeof *words);
    if (!words)
        return -ENOMEM;
    memset(words, 0, P7_WSIZE * sizeof *words);
    if (fs->readonly)
        return -EROFS;
    for (uint32_t i = 0; i < P7_WSIZE; i++)
        words[i] = fs->desc.word->get(buf, i);
    return write_words(fs, bno, words);
}

/* PDP-7's indirect-entry codec (the descriptor's ind_get/ind_put override):
 * the word container codec, applied to the block buffer. */
filsys_bno_t p7_ind_get(const filsys_edition_t *fs, const uint8_t *buf, uint32_t i) {
    return fs->desc.word->get(buf, i);
}
void p7_ind_put(const filsys_edition_t *fs, uint8_t *buf, uint32_t i, filsys_bno_t v) {
    /* a block number here is below the volume's size, which fits 18 bits */
    fs->desc.word->put(buf, i, (uint32_t)v);
}

/* ---- file data codecs -----------------------------------------------------
 * How a file's 18-bit words appear as its bytes; the block of 64 words is the
 * mount's bsize bytes.  text7, the default, is two 7-bit ASCII characters a
 * word, in the low bits of each 9-bit half: text reads as text, four bits a
 * word are not seen.  The others keep every bit.  simh32 is a word in a
 * 4-byte little-endian slot, as simh's disk images have it; raw18 packs the
 * words with no gap, the first bit the first byte's highest. */
struct p7_data_codec {
    const char *name;
    uint32_t block_bytes;
    void (*get)(const uint32_t *words, uint8_t *buf);
    int (*put)(uint32_t *words, const uint8_t *buf);   /* 0 or -EINVAL */
};

static void text7_get(const uint32_t *words, uint8_t *buf) {
    for (uint32_t i = 0; i < P7_WSIZE; i++) {
        buf[2 * i]     = (uint8_t)((words[i] >> 9) & 0x7f);
        buf[2 * i + 1] = (uint8_t)(words[i] & 0x7f);
    }
}
static int text7_put(uint32_t *words, const uint8_t *buf) {
    for (uint32_t i = 0; i < P7_WSIZE; i++)
        words[i] = ((uint32_t)(buf[2 * i] & 0x7f) << 9) | (uint32_t)(buf[2 * i + 1] & 0x7f);
    return 0;
}

static void simh32_get(const uint32_t *words, uint8_t *buf) {
    for (uint32_t i = 0; i < P7_WSIZE; i++)
        bo_le.put32(buf + 4 * i, words[i]);
}
static int simh32_put(uint32_t *words, const uint8_t *buf) {
    for (uint32_t i = 0; i < P7_WSIZE; i++) {
        words[i] = bo_le.get32(buf + 4 * i);
        if (words[i] > P7_MAXWORD)
            return -EINVAL;     /* no word holds it */
    }
    return 0;
}

static void raw18_get(const uint32_t *words, uint8_t *buf) {
    for (uint32_t i = 0; i < P7_WSIZE; i++)
        bo_put18packed(buf, i, words[i]);
}
static int raw18_put(uint32_t *words, const uint8_t *buf) {
    for (uint32_t i = 0; i < P7_WSIZE; i++)
        words[i] = bo_get18packed(buf, i);
    return 0;
}

static const p7_data_codec_t data_codecs[] = {
    { "text7",  P7_WSIZE * 2,      text7_get,  text7_put  },
    { "simh32", P7_WSIZE * 4,      simh32_get, simh32_put },
    { "raw18",  P7_WSIZE * 18 / 8, raw18_get,  raw18_put  },
};

const p7_data_codec_t *filsys_data_codec_by_name(const char *name) {
    for (size_t i = 0; i < sizeof data_codecs / sizeof data_codecs[0]; i++)
        if (!strcmp(name, data_codecs[i].name))
            return &data_codecs[i];
    return NULL;
}

/* Whether a byte fits depends only on where in its word it falls, so a write
 * is refused whole, before a block is allocated for it. */
int filsys_data_codec_takes(const p7_data_codec_t *c, const uint8_t *buf,
                            size_t n, uint64_t off) {
    if (c->put != simh32_put)
        return 0;
    for (size_t i = 0; i < n; i++) {
        uint32_t at = (uint32_t)(off + i) & 3;
        if ((at == 2 && buf[i] > P7_MAXWORD >> 16) || (at == 3 && buf[i]))
            return -EINVAL;
    }
    return 0;
}

uint32_t filsys_data_codec_bytes(const p7_data_codec_t *c) {
    return c->block_bytes;
}

static const p7_data_codec_t *data_codec(const filsys_edition_t *fs) {
    return fs->data_codec ? fs->data_codec : &data_codecs[0];
}

/* The fewest words whose bytes cover `size` of them, and the bytes of `n`
 * words; the second undone by the first. */
static uint32_t words_in(const filsys_edition_t *fs, uint64_t size) {
    return size ? (uint32_t)filsys_div((size - 1) * P7_WSIZE, fs->desc.bsize) + 1 : 0;
}
static uint64_t bytes_of(const filsys_edition_t *fs, uint32_t n) {
    return filsys_div((uint64_t)n * fs->desc.bsize + P7_WSIZE - 1, P7_WSIZE);
}

static int p7fs_blk_get(filsys_edition_t *fs, filsys_bno_t bno, uint8_t *buf) {
    uint32_t *words = filsys_scratch(fs, SC_P7FS_BLK_GET_WORDS, P7_WSIZE * sizeof *words);
    if (!words)
        return -ENOMEM;
    memset(words, 0, P7_WSIZE * sizeof *words);
    p7fs_t *f = fs;
    if (read_words(f, bno, words))
        return -EIO;
    data_codec(fs)->get(words, buf);
    return 0;
}

static int p7fs_blk_put(filsys_edition_t *fs, filsys_bno_t bno, const uint8_t *buf) {
    uint32_t *words = filsys_scratch(fs, SC_P7FS_BLK_PUT_WORDS, P7_WSIZE * sizeof *words);
    if (!words)
        return -ENOMEM;
    memset(words, 0, P7_WSIZE * sizeof *words);
    p7fs_t *f = fs;
    if (f->readonly)
        return -EROFS;
    int rc = data_codec(fs)->put(words, buf);
    if (rc)
        return rc;
    return write_words(f, bno, words);
}

int p7fs_read_inode(p7fs_t *fs, uint32_t ino, p7_inode_t *ip) {
    uint32_t *words = filsys_scratch(fs, SC_P7FS_READ_INODE_WORDS, P7_WSIZE * sizeof *words);
    if (!words)
        return -ENOMEM;
    memset(words, 0, P7_WSIZE * sizeof *words);
    if (ino == 0 || ino > P7_MAXINO)
        return -EINVAL;
    if (read_words(fs, p7_itod(ino), words))
        return -EIO;
    const uint32_t *d = words + p7_itoo(ino);
    memset(ip, 0, sizeof(*ip));
    ip->ino   = ino;
    ip->mode  = d[0];               /* 18-bit flags */
    ip->nlink = -sign18(d[9]);              /* stored negative */
    ip->uid   = (uint16_t)sign18(d[8]);
    ip->gid   = 0;                  /* no gid */
    ip->size  = bytes_of(fs, d[10]);
    for (int i = 0; i < P7_NIADDR; i++)
        ip->addr[i] = d[1 + i];
    /* mkfs7 stores the size in words and NUL-pads the low half of the last word
     * for an odd byte count; recover the byte-exact size for regular files
     * (directories are always a whole number of 8-word dirents).  Read as
     * words (simh32, raw18), a file is the words it has. */
    if (data_codec(fs) == &data_codecs[0] &&
        !(ip->mode & (P7_IDIR | P7_ISPEC)) && ip->size > 0) {
        uint32_t lastw;
        if (inode_read_word(fs, ip, d[10] - 1, &lastw) == 0 &&
            (lastw & 0x1ff) == 0)
            ip->size--;
    }
    ip->atime = ip->mtime = ip->ctime = 0;   /* PDP-7 has no timestamps */
    return 0;
}

int p7fs_write_inode(p7fs_t *fs, uint32_t ino, const p7_inode_t *ip) {
    uint32_t *words = filsys_scratch(fs, SC_P7FS_WRITE_INODE_WORDS, P7_WSIZE * sizeof *words);
    if (!words)
        return -ENOMEM;
    memset(words, 0, P7_WSIZE * sizeof *words);
    if (ino == 0 || ino > P7_MAXINO)
        return -EINVAL;
    if (fs->readonly)
        return -EROFS;
    /* Allocator state before reference: flush block 0 (the free-list head and
     * the inode bits) before this inode's reference to a newly-allocated
     * block/inode, so a crash can't leave it both free and referenced. */
    if (fs->fl_dirty) {
        int rc = super_write(fs);
        if (rc)
            return rc;
    }
    if (read_words(fs, p7_itod(ino), words))
        return -EIO;
    uint32_t *d = words + p7_itoo(ino);
    d[0] = ip->mode & P7_MAXWORD;
    for (int i = 0; i < P7_NIADDR; i++)
        d[1 + i] = ip->addr[i] & P7_MAXWORD;
    d[8]  = (uint16_t)ip->uid & P7_MAXWORD;
    d[9]  = (uint32_t)(-(int32_t)ip->nlink) & P7_MAXWORD;   /* stored negative */
    d[10] = words_in(fs, ip->size) & P7_MAXWORD;            /* bytes -> words (round up) */
    /* d[11] (uniq) is left untouched */
    return write_words(fs, p7_itod(ino), words);
}

/* ---- allocation (free list) --------------------------------------------- */

int p7fs_balloc(p7fs_t *fs, filsys_bno_t *bno) {
    uint32_t *words = filsys_scratch(fs, SC_P7FS_BALLOC_WORDS, P7_WSIZE * sizeof *words);
    uint32_t *z = filsys_scratch(fs, SC_P7FS_BALLOC_Z, P7_WSIZE * sizeof *z);
    if (!words || !z) {
        return -ENOMEM;
    }
    memset(words, 0, P7_WSIZE * sizeof *words);
    memset(z, 0, P7_WSIZE * sizeof *z);
    if (fs->readonly)
        return -EROFS;
    uint32_t h = fs->freelist;
    if (h == 0)
        return -ENOSPC;
    if (read_words(fs, h, words))
        return -EIO;
    int last = 0;
    for (int i = 1; i <= 9; i++)
        if (words[i] != 0)
            last = i;
    if (last == 0) {
        /* node exhausted: its own block is the free block now */
        fs->freelist = words[0] & P7_MAXWORD;
        *bno = h;
    } else {
        *bno = words[last];
        words[last] = 0;
        if (write_words(fs, h, words))
            return -EIO;
    }
    /* Zero the freshly-allocated block so a deleted file's data doesn't leak
     * into a new one (V7's alloc() clrbuf()s). */
    if (write_words(fs, *bno, z))
        return -EIO;
    fs->fl_dirty = 1;   /* free-list head changed: flush before reference */
    filsys_instr_balloc(*bno);
    return 0;
}

int p7fs_bfree(p7fs_t *fs, filsys_bno_t bno) {
    uint32_t *words = filsys_scratch(fs, SC_P7FS_BFREE_WORDS, P7_WSIZE * sizeof *words);
    uint32_t *nw = filsys_scratch(fs, SC_P7FS_BFREE_NW, P7_WSIZE * sizeof *nw);
    if (!words || !nw) {
        return -ENOMEM;
    }
    memset(words, 0, P7_WSIZE * sizeof *words);
    memset(nw, 0, P7_WSIZE * sizeof *nw);
    if (bno == 0 || fs->readonly)
        return 0;
    filsys_instr_bfree(bno);
    /* The list is moved to a block only once the block is written: on a
     * failure the block is leaked, not put on a list that is not there. */
    uint32_t h = fs->freelist;
    if (h == 0) {
        memset(words, 0, P7_WSIZE * sizeof *words);
        int rc = write_words(fs, bno, words);   /* lone node holding itself */
        if (!rc)
            fs->freelist = (uint32_t)bno;
        return rc;
    }
    if (read_words(fs, h, words))
        return -EIO;
    for (int i = 1; i <= 9; i++) {
        if (words[i] == 0) {
            words[i] = (uint32_t)bno;
            return write_words(fs, h, words);
        }
    }
    /* head node full: the freed block becomes a new empty head node */
    nw[0] = h;
    int rc = write_words(fs, bno, nw);
    if (!rc)
        fs->freelist = (uint32_t)bno;
    return rc;
}

int p7fs_ialloc(p7fs_t *fs, uint32_t *ino) {
    uint32_t *words = filsys_scratch(fs, SC_P7FS_IALLOC_WORDS, P7_WSIZE * sizeof *words);
    if (!words)
        return -ENOMEM;
    memset(words, 0, P7_WSIZE * sizeof *words);
    if (fs->readonly)
        return -EROFS;
    for (uint32_t i = 1; i <= P7_MAXINO; i++) {
        if (read_words(fs, p7_itod(i), words))
            return -EIO;
        uint32_t *d = words + p7_itoo(i);
        if (!(d[0] & P7_IUSED)) {
            memset(d, 0, P7_INODESZ * sizeof(uint32_t));
            d[0]  = P7_IUSED;
            d[9]  = P7_MAXWORD;           /* nlink = -1 (one link) */
            d[11] = i & P7_MAXWORD;       /* uniq = inode number */
            if (write_words(fs, p7_itod(i), words))
                return -EIO;
            fs->fl_dirty = 1;   /* inode list changed: flush before reference */
            filsys_instr_ialloc(i);
            *ino = i;
            return 0;
        }
    }
    return -ENOSPC;
}

void p7fs_ifree(p7fs_t *fs, uint32_t ino) {
    uint32_t *words = filsys_scratch(fs, SC_P7FS_IFREE_WORDS, P7_WSIZE * sizeof *words);
    if (!words)
        return;
    memset(words, 0, P7_WSIZE * sizeof *words);
    if (ino == 0 || ino > P7_MAXINO || fs->readonly)
        return;
    if (read_words(fs, p7_itod(ino), words))
        return;
    memset(words + p7_itoo(ino), 0, P7_INODESZ * sizeof(uint32_t));
    write_words(fs, p7_itod(ino), words);
    filsys_instr_ifree(ino);
}

/* ---- file data ----------------------------------------------------------
 * Shared with the V7 engine: blk_get/blk_put unpack each block to bsize
 * logical bytes, so filsys_file_read/write apply unchanged.
 */

/* ---- directories -------------------------------------------------------- */

int p7fs_dir_iter(filsys_iter_state_t *st, uint32_t *ino, const char **name,
                  uint16_t *namlen, uint64_t *next_off) {
    filsys_edition_t *fs = st->fs;
    filsys_inode_t *ip = &st->ip;
    uint64_t tok = st->next_off;

    /* The two synthetic entries come first (a real PDP-7 disk has no on-disk
     * "." / "..").  The iterator's buffer doubles as a name scratch. */
    if (tok == 0) {
        st->buf[0] = '.';
        st->buf[1] = 0;
        *ino = ip->ino;
        *name = (const char *)st->buf;
        *namlen = 1;
        *next_off = 1;
        st->next_off = 1;
        return 1;
    }
    if (tok == 1) {
        memcpy(st->buf, "..", 3);
        *ino = P7_ROOTINO;
        *name = (const char *)st->buf;
        *namlen = 2;
        *next_off = 2;
        st->next_off = 2;
        return 1;
    }

    uint32_t ndirents = words_in(fs, ip->size) / P7_DIRENTSZ;
    for (uint32_t d = (uint32_t)(tok - 2); d < ndirents; d++) {
        uint32_t base = d * P7_DIRENTSZ;
        uint32_t dino;
        if (inode_read_word(fs, ip, base, &dino))
            return -EIO;
        if (dino == 0)
            continue;
        uint32_t namew[4];
        for (uint32_t w = 0; w < 4; w++)
            if (inode_read_word(fs, ip, base + 1 + w, &namew[w]))
                return -EIO;
        char ent[P7_DIRSIZ + 1];
        unpack_name(namew, ent);
        if (!strcmp(ent, ".") || !strcmp(ent, ".."))
            continue;   /* synthesized above; a mkdir'd copy is redundant */
        *ino = (uint32_t)dino;
        memcpy(st->buf, ent, P7_DIRSIZ + 1);
        *name = (const char *)st->buf;
        *namlen = (uint16_t)strlen(ent);
        st->next_off = (uint64_t)(d + 1) + 2;
        *next_off = st->next_off;
        return 1;
    }
    return 0;
}

int p7fs_dir_add(p7fs_t *fs, p7_inode_t *ip, uint32_t ino, const char *name) {
    size_t namelen = strlen(name);
    if (namelen == 0 || namelen > P7_DIRSIZ)
        return -ENAMETOOLONG;
    if (strchr(name, '/'))
        return -EINVAL;
    if (fs->readonly)
        return -EROFS;

    uint32_t nwords = words_in(fs, ip->size);
    size_t ndirents = nwords / P7_DIRENTSZ;

    /* pack the name (space-padded to 8) into four 2-char words */
    char padded[P7_DIRSIZ];
    memset(padded, ' ', P7_DIRSIZ);
    memcpy(padded, name, namelen);
    uint32_t namew[4];
    for (uint32_t w = 0; w < 4; w++)
        namew[w] = ((uint32_t)(padded[2 * w] & 0x7f) << 9) | (padded[2 * w + 1] & 0x7f);

    /* find a free slot (inode number word == 0) */
    size_t slot = SIZE_MAX;
    for (size_t d = 0; d < ndirents; d++) {
        uint32_t dino;
        if (inode_read_word(fs, ip, (uint32_t)(d * P7_DIRENTSZ), &dino))
            return -EIO;
        if (dino == 0) {
            slot = d * P7_DIRENTSZ;
            break;
        }
    }
    if (slot == SIZE_MAX) {
        slot = ndirents * P7_DIRENTSZ;
        nwords += P7_DIRENTSZ;
    }

    if (inode_write_word(fs, ip, (uint32_t)slot, ino))
        return -EIO;
    for (uint32_t w = 0; w < 4; w++)
        if (inode_write_word(fs, ip, (uint32_t)slot + 1 + w, namew[w]))
            return -EIO;
    if (inode_write_word(fs, ip, (uint32_t)slot + 5, ino & P7_MAXWORD))   /* uniq */
        return -EIO;

    ip->size = bytes_of(fs, nwords);
    return p7fs_write_inode(fs, ip->ino, ip);
}

int p7fs_dir_remove(p7fs_t *fs, p7_inode_t *ip, const char *name) {
    if (fs->readonly)
        return -EROFS;
    uint32_t nwords = words_in(fs, ip->size);
    size_t ndirents = nwords / P7_DIRENTSZ;
    for (size_t d = 0; d < ndirents; d++) {
        uint32_t base = (uint32_t)(d * P7_DIRENTSZ);
        uint32_t dino;
        if (inode_read_word(fs, ip, base, &dino))
            return -EIO;
        if (dino == 0)
            continue;
        uint32_t namew[4];
        for (uint32_t w = 0; w < 4; w++)
            if (inode_read_word(fs, ip, base + 1 + w, &namew[w]))
                return -EIO;
        char ent[P7_DIRSIZ + 1];
        unpack_name(namew, ent);
        if (!strcmp(ent, name))
            return inode_write_word(fs, ip, base, 0);   /* zero the i-number */
    }
    return -ENOENT;
}

int p7fs_dir_lookup(p7fs_t *fs, p7_inode_t *ip, const char *name, uint32_t *ino) {
    /* "." and ".." are synthesized by the iterator; a lookup must agree. */
    if (!strcmp(name, "."))  { *ino = ip->ino;      return 0; }
    if (!strcmp(name, "..")) { *ino = P7_ROOTINO;   return 0; }
    uint32_t nwords = words_in(fs, ip->size);
    size_t ndirents = nwords / P7_DIRENTSZ;
    for (size_t d = 0; d < ndirents; d++) {
        uint32_t base = (uint32_t)(d * P7_DIRENTSZ);
        uint32_t dino;
        if (inode_read_word(fs, ip, base, &dino))
            return -EIO;
        if (dino == 0)
            continue;
        uint32_t namew[4];
        for (uint32_t w = 0; w < 4; w++)
            if (inode_read_word(fs, ip, base + 1 + w, &namew[w]))
                return -EIO;
        char ent[P7_DIRSIZ + 1];
        unpack_name(namew, ent);
        if (!strcmp(ent, name)) {
            *ino = dino;
            return 0;
        }
    }
    return -ENOENT;
}

/* Rebuild the free list from the usage bitmap (icheck -s), chaining unused
 * data blocks back through the 9-per-node free-list allocator. */
static filsys_bno_t p7fs_makefree(filsys_edition_t *fs, filsys_chkctx_t *cx)
{
    p7fs_t *f = fs;
    uint32_t nfree = 0;
    f->freelist = 0;
    f->fl.tfree = 0;
    for (uint32_t b = P7_KDATA - 1; b >= P7_DATASTART; b--) {
        uint32_t off = b - P7_DATASTART;
        if (!(cx->bmap[off >> 3] & (uint8_t)(1u << (off & 7)))) {
            if (p7fs_bfree(f, b))
                cx->errors++;
            else
                nfree++;
        }
    }
    f->fl.tfree = nfree;
    super_write(f);
    return nfree;
}

/* Preen for the PDP-7: fix link counts and reconnect orphaned regular files to
 * lost+found.  The PDP-7 directory has no on-disk "." and ".." (the iterator
 * synthesizes them), so lost+found is created empty -- its "." and ".." are
 * synthesized on read. */
/* Classify an inode's mode into a checker state.  The PDP-7 has two type bits,
 * P7_IDIR and P7_ISPEC (device); every other allocated inode is a regular
 * file, so there is no unknown type. */
static uint8_t p7_inode_state(filsys_edition_t *fs, uint32_t ino, uint32_t mode) {
    (void)fs; (void)ino;
    if (!(mode & P7_IUSED))
        return FILSYS_IN_UNALLOC;
    if (mode & P7_IDIR)  return FILSYS_IN_IDIR;
    if (mode & P7_ISPEC) return FILSYS_IN_ICHR;   /* special (device) file */
    return FILSYS_IN_IREG;
}

static uint32_t p7_chk_maxino(filsys_edition_t *fs)     { (void)fs; return P7_MAXINO; }
static filsys_bno_t p7_chk_data_start(filsys_edition_t *fs) { (void)fs; return P7_DATASTART; }
static filsys_bno_t p7_chk_data_end(filsys_edition_t *fs)   { (void)fs; return P7_KDATA; }
/* Walk the PDP-7 on-disk free list (9 free blocks per 64-word node), marking
 * free blocks into cx->inode->bmap and counting them. */
static void p7_chk_walk_free_with(filsys_edition_t *fs, filsys_chkctx_t *cx, filsys_check_t *rep,
        uint32_t *fl) {
    p7fs_t *f = fs;
    uint8_t *freeb = filsys_alloc(FILSYS_AL_SCRATCH, cx->nblk ? cx->nblk : 1, 1);
    if (!freeb)
        return;
    filsys_bno_t head = f->freelist, guard = 0;
    while (head && guard++ < P7_NBLOCKS) {
        if (read_words(f, head, fl)) {
            filsys_say(fs, "free-list block %llu unreadable\n", head);
            rep->errors++;
            break;
        }
        if (head >= P7_DATASTART && head < P7_KDATA) {
            filsys_bno_t off = head - P7_DATASTART;
            freeb[off >> 3] |= (uint8_t)(1u << (off & 7));
        }
        for (int i = 1; i <= 9; i++) {
            uint32_t b = fl[i];
            if (b == 0)
                continue;
            if (b < P7_DATASTART || b >= P7_KDATA) {
                filsys_say(fs, "free block %u out of range\n", b);
                rep->errors++;
                continue;
            }
            uint32_t off = b - P7_DATASTART;
            freeb[off >> 3] |= (uint8_t)(1u << (off & 7));
        }
        head = fl[0] & P7_MAXWORD;
    }
    for (uint32_t b = P7_DATASTART; b < P7_KDATA; b++) {
        uint32_t off = b - P7_DATASTART;
        int fre = freeb[off >> 3] & (uint8_t)(1u << (off & 7));
        if (!fre)
            continue;
        rep->free_blocks++;
        uint8_t m = (uint8_t)(1u << (off & 7));
        if (cx->bmap[off >> 3] & m) {
            filsys_say(fs, "block %u used and free\n", b);
            cx->dup_blocks++;
            rep->errors++;
        } else {
            cx->bmap[off >> 3] |= m;
        }
    }
    filsys_free(FILSYS_AL_SCRATCH, freeb, cx->nblk ? cx->nblk : 1);
}

static void p7_chk_walk_free(filsys_edition_t *fs, filsys_chkctx_t *cx, filsys_check_t *rep) {
    struct {
        uint32_t fl[P7_WSIZE];
    } *b = filsys_alloc(FILSYS_AL_SCRATCH, sizeof *b, 1);
    if (!b)
        {
        filsys_say(fs, "free list not walked: out of memory\n");
        rep->errors++;
        return;
    }
    p7_chk_walk_free_with(fs, cx, rep, b->fl);
    filsys_free(FILSYS_AL_SCRATCH, b, sizeof *b);
}

int p7fs_check(p7fs_t *fs, p7_check_t *rep, int mode) {
    return filsys_check_common(&fs->desc, fs, rep, mode);
}

/* ---- ops table ----------------------------------------------------------
 * Each op takes `void *` (the backend state).  The adapters forward to the
 * typed backend function; the `void *` argument converts implicitly to
 * p7fs_t*, so there is no cast anywhere. */

static uint32_t p7fs_blocksize_op(const filsys_desc_t *fs) { return fs->bsize; }

static uint64_t p7fs_max_file_op(const filsys_desc_t *fs) {
    return (uint64_t)P7_NIADDR * P7_NINDIR * fs->bsize;   /* 7*64 blocks */
}

static void p7fs_statfs_op(filsys_edition_t *fs, filsys_statfs_t *st) {
    p7fs_t *p7 = fs;
    st->blocks = P7_NBLOCKS;
    st->bfree = st->bavail = p7->fl.tfree;
    st->files = P7_MAXINO;
    st->ffree = 0;   /* not tracked (read-only) */
}
static const struct filsys_dir_ops dir_pdp7 = {
    .dir_iter   = p7fs_dir_iter,
    .dir_add    = p7fs_dir_add,
    .dir_remove = p7fs_dir_remove,
    .dir_lookup = p7fs_dir_lookup,
};
static const struct filsys_inode_ops inode_pdp7 = {
    .read_inode  = p7fs_read_inode,
    .write_inode = p7fs_write_inode,
    .bmap        = filsys_bmap,
    .inode_state = p7_inode_state,
    .allocated_blocks = filsys_allocated_blocks,
};

/* PDP-7 (V0) probe: word-addressed, no magic.  The free-list head is block 0
 * word 0; validate the chain and the root "dd" directory.  The container codec
 * is not known a priori, so try all three at both surfaces (0 and surface 1). */
static int p7_probe_read_with(filsys_edition_t *fmt, const filsys_io_t *io,
                         const word_codec_t *wc, uint64_t base, filsys_bno_t bno, uint32_t *words,
        uint8_t *raw) {
    off_t pos = (off_t)base + (off_t)bno * wc->block_bytes;
    if (io->read(fmt, raw, wc->block_bytes, pos) != 0)
        return -1;
    for (uint32_t i = 0; i < P7_WSIZE; i++)
        words[i] = wc->get(raw, i);
    return 0;
}

static int p7_probe_read(filsys_edition_t *fmt, const filsys_io_t *io,
                         const word_codec_t *wc, uint64_t base, filsys_bno_t bno, uint32_t *words) {
    struct {
        uint8_t raw[P7_MAXBLOCKBYTES];
    } *b = filsys_alloc(FILSYS_AL_SCRATCH, sizeof *b, 1);
    if (!b)
        return -1;
    int rc = p7_probe_read_with(fmt, io, wc, base, bno, words, b->raw);
    filsys_free(FILSYS_AL_SCRATCH, b, sizeof *b);
    return rc;
}

static int p7_probe_blocks(filsys_edition_t *fmt, const filsys_io_t *io,
                            const word_codec_t *wc, uint64_t base,
                            uint32_t *segs, const char **why,
                           uint32_t *words, uint8_t *seen) {
    if (p7_probe_read(fmt, io, wc, base, 0, words) != 0)
        return 0;
    filsys_bno_t head = words[0];
    if (head == 0)
        return 0;
    uint32_t hops = 0, s = 0;
    while (head != 0) {
        if (head < P7_DATASTART || head >= P7_KDATA) { *why = "chain leaves fs"; return 0; }
        if (++hops > P7_NBLOCKS) { *why = "chain too long"; return 0; }
        if (seen[head >> 3] & (1u << (head & 7))) { *why = "chain cycles"; return 0; }
        seen[head >> 3] |= (uint8_t)(1u << (head & 7));
        if (p7_probe_read(fmt, io, wc, base, head, words) != 0) { *why = "chain read error"; return 0; }
        for (int i = 1; i <= 9; i++) {
            uint32_t fb = words[i];
            if (fb != 0 && (fb < P7_DATASTART || fb >= P7_KDATA)) { *why = "chain entry out of range"; return 0; }
        }
        head = words[0];
        s++;
    }
    if (p7_probe_read(fmt, io, wc, base, P7_FIRSTINOBLK, words) != 0)
        return 0;
    /* The root "dd": two flag bits alone are met by a quarter of random data
     * (a V7 disk's blocks read as PDP-7 words passed after ordinary use), so
     * the whole inode must be a directory's: in use, not special, linked, a
     * size of whole 8-word entries, a first block, and its blocks in the
     * data area. */
    const uint32_t *d = words + P7_INODESZ * (P7_ROOTINO % P7_INOPB);
    uint32_t flags = d[0];
    if ((flags & (P7_IUSED | P7_IDIR | P7_ISPEC)) != (P7_IUSED | P7_IDIR)) { *why = "root inode is not a directory"; return 0; }
    int32_t nlink = -sign18(d[9]);
    if (nlink < 1 || nlink > P7_MAXINO) { *why = "root link count out of range"; return 0; }
    uint32_t sz = d[10];
    /* 0 is an empty root: "." and ".." are made up, not stored (mkfs7). */
    if (sz % P7_DIRENTSZ != 0 || sz > (uint32_t)P7_NIADDR * P7_NINDIR * P7_WSIZE) { *why = "root size is not whole entries"; return 0; }
    if (d[1] == 0) { *why = "root has no block"; return 0; }
    for (int i = 1; i <= P7_NIADDR; i++)
        if (d[i] != 0 && (d[i] < P7_DATASTART || d[i] >= P7_KDATA)) { *why = "root block out of range"; return 0; }
    *segs = s;
    return 1;
}

static int p7_probe_surface(filsys_edition_t *fmt, const filsys_io_t *io,
                            const word_codec_t *wc, uint64_t base,
                            uint32_t *segs, const char **why) {
    /* a block and the chain's marks: too much for a kernel's stack */
    enum { WORDS = P7_WSIZE * sizeof(uint32_t), LEN = WORDS + P7_NBLOCKS / 8 };
    uint32_t *words = filsys_alloc(FILSYS_AL_SCRATCH, LEN, 1);
    if (!words)
        return 0;
    int found = p7_probe_blocks(fmt, io, wc, base, segs, why, words,
                                (uint8_t *)words + WORDS);
    filsys_free(FILSYS_AL_SCRATCH, words, LEN);
    return found;
}

static int p7_probe(filsys_edition_t *fmt, const filsys_io_t *io,
                    uint64_t base, int bsize, uint64_t nbytes, filsys_probe_t *res)
{
    (void)bsize;
    static const struct { const word_codec_t *codec; const char *name; } containers[] = {
        { &word_rb09, "rb09" },
        { &word_packed18, "packed18" },
        { &word_rim, "rim" },
    };
    for (size_t i = 0; i < sizeof containers / sizeof containers[0]; i++) {
        const word_codec_t *wc = containers[i].codec;
        uint64_t surf = (uint64_t)P7_NBLOCKS * wc->block_bytes;
        /* at the offset asked about, and as its surface 1 */
        uint64_t bases[2] = { base, base + surf };
        for (int b = 0; b < 2; b++) {
            uint64_t bb = bases[b];
            if (nbytes < bb + (uint64_t)P7_KDATA * wc->block_bytes)
                continue;
            uint32_t segs = 0;
            const char *why = NULL;
            if (p7_probe_surface(fmt, io, wc, bb, &segs, &why) == 1) {
                filsys_probe_class(res, FILSYS_CLASS_PDP7);
                res->packing = containers[i].name;
                res->segs = segs;
                res->base = bb;
                res->conf = FILSYS_PROBE_STRUCTURAL;
                return 1;
            }
        }
    }
    return 0;
}

const struct filsys_ops p7fs_ops = {
    .name        = "pdp7",
    .dir         = &dir_pdp7,
    .inode       = &inode_pdp7,
    .blocksize   = p7fs_blocksize_op,   /* 64 words in the data codec's bytes */
    .probe       = p7_probe,
    .open        = p7fs_open,
    .close       = p7fs_close,
    .sync        = p7fs_sync,
    .read_block  = p7fs_read_block,
    .write_block = p7fs_write_block,
    .blk_get     = p7fs_blk_get,
    .blk_put     = p7fs_blk_put,
    .ialloc      = p7fs_ialloc,
    .ifree       = p7fs_ifree,
    .check       = filsys_check_op,
    .maxino      = p7_chk_maxino,
    .data_start  = p7_chk_data_start,
    .data_end    = p7_chk_data_end,
    .walk_free   = p7_chk_walk_free,
    .makefree    = p7fs_makefree,
    .is_clean    = filsys_is_clean,
    .statfs      = p7fs_statfs_op,
    .max_file    = p7fs_max_file_op,
};

/* ---- allocator vtable: PDP-7's on-disk free list ------------------------ */

const alloc_ops_t pdp7_alloc_ops = {
    .balloc = p7fs_balloc,
    .bfree  = p7fs_bfree,
    .ialloc = p7fs_ialloc,
    .ifree  = p7fs_ifree,
    .sync   = p7fs_sync,
};
