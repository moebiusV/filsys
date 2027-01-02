/* filsys_mkfs.c - image creation (mkfs) folded into the library.
 *
 * The mkfs driver used to live in mkfs.filsys.c, half on the library's ops
 * vtable and half on raw pread/pwrite against a file descriptor.  It is folded
 * here so image creation is one library call that writes through the same
 * fault-injectable byte-slice transport (filsys_io_t) as every other metadata
 * write, and so the crash-prefix enumerator can cover it.
 *
 * `filsys_mkfs` is internal (filsys_ops.h): the io type is not part of the
 * public filsys.h surface.  mkfs.filsys.c reduces to argument parsing plus a
 * call; the free-list-cache editions (V7/32V/Coherent/Xenix/BSD/SysV/V6/V8..V10)
 * share one driver, while the genuinely different layouts -- V1's dual-bitmap
 * superblock and the word-addressed PDP-7 -- keep their own implementations
 * behind the same entry point.
 *
 * SPDX-License-Identifier: ISC */
#include <config.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <time.h>
#include <stdarg.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>

#include "filsys.h"
#include "filsys_ops.h"
#include "v1fs.h"
#include "v7fs.h"
#include "pdp7fs.h"
#include "ffs.h"

static _Thread_local char mkfs_errbuf[256];

static int fail(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(mkfs_errbuf, sizeof mkfs_errbuf, fmt, ap);
    va_end(ap);
    return -1;
}

/* Write one logical block through the transport.  Return 0, or -1 on a short
 * write. */
static int pblock(filsys_edition_t *fs, filsys_bno_t bno, const uint8_t *buf)
{
    if (fs->io->write(fs, buf, fs->desc.bsize, (off_t)bno * fs->desc.bsize + (off_t)fs->base))
        return fail("write error at block %u\n", bno);
    return 0;
}

/* ---- shared mkfs driver (free-list-cache editions: V7/32V/Coherent/Xenix/
 *      2.9BSD/V6/2.11BSD/V8..V10) ------------------------------------------- */

/* One hook per format: the parts that genuinely differ are the i-list sizing
 * and the seed (reserved + root) inodes/directories.  Everything else -- the
 * allocator, the inode codec, the free-list build with its per-edition
 * interleave, and the superblock layout -- comes from the library's ops/alloc
 * vtable. */
struct mkfs_fmt {
    filsys_bno_t (*isize)(filsys_bno_t blocks, uint32_t ipb);  /* -> fs->isize */
    uint32_t (*seed)(filsys_edition_t *fs);            /* returns used inodes */
};

static filsys_bno_t isize_v7(filsys_bno_t blocks, uint32_t ipb)
{
    filsys_bno_t isz = blocks / 25;
    if (isz == 0)
        isz = 1;
    if (isz > 65500 / ipb)
        isz = 65500 / ipb;
    return isz + 2;   /* s_isize is the first data block */
}

/* System V Release 2 and 4 (UNIX PC 3.51 mkfs.c, AT&T's SVR2 code): with no
 * inode count given, one inode for every four blocks, n = nb / (NBINODE * 4)
 * blocks of them, at least one, and no more than 65500 inodes. */
static filsys_bno_t isize_sysv(filsys_bno_t blocks, uint32_t ipb)
{
    filsys_bno_t isz = blocks / (ipb * 4);
    if (isz == 0)
        isz = 1;
    if (isz > 65500 / ipb)
        isz = 65500 / ipb;
    return isz + 2;   /* s_isize is the first data block */
}

/* RetroBSD's fsutil: an inode for every 16 blocks, whole i-list blocks. */
static filsys_bno_t isize_retrobsd(filsys_bno_t blocks, uint32_t ipb)
{
    return 1 + (blocks / 16 + ipb - 1) / ipb;
}

static filsys_bno_t isize_v6(filsys_bno_t blocks, uint32_t ipb)
{
    (void)ipb;
    filsys_bno_t isz = blocks / (43 + blocks / 1000);
    if (isz == 0)
        isz = 1;
    return isz;       /* s_isize counts i-list blocks */
}

/* V8-family: s_isize is the first data block; mkbitfs picks
 * (size - 2) / (1 + INOPB) and caps the inode count at 65536 (16-bit ino_t). */
static filsys_bno_t isize_v8(filsys_bno_t blocks, uint32_t ipb)
{
    filsys_bno_t isz = (blocks - 2) / (1 + ipb);
    if (isz < 3)
        isz = 3;                 /* need block 2 for inode 2 (the root) */
    if (isz > 65536 / ipb)
        isz = 65536 / ipb;
    return isz;                  /* s_isize is the first data block */
}

/* Write the root directory (a one-block directory holding "." and "..") and its
 * inode.  Used by seed_v7, after the bad-block inode;
 * the bootstrap block is allocated through the edition's allocator, but the
 * entries are encoded here rather than through dir_add so mkfs writes the
 * root before any namespace machinery exists. */
static void seed_root(filsys_edition_t *fs) {
    uint8_t db[V7_MAXBSIZE] = {0};
    filsys_inode_t ip;

    filsys_bno_t bno;
    fs->desc.alloc->balloc(fs, &bno);
    memset(db, 0, fs->desc.bsize);
    fs->desc.bo->put16(db, fs->desc.rootino);
    memcpy(db + 2, ".", 1);
    fs->desc.bo->put16(db + fs->desc.dirent_size, fs->desc.rootino);
    memcpy(db + fs->desc.dirent_size + 2, "..", 2);
    fs->desc.ops->write_block(fs, bno, db);

    memset(&ip, 0, sizeof ip);
    ip.ino = fs->desc.rootino;
    ip.mode = fs->desc.ifdir | 0777;
    ip.nlink = 2;
    ip.size = 2 * fs->desc.dirent_size;
    ip.addr[0] = bno;
    fs->desc.ops->inode->write_inode(fs, fs->desc.rootino, &ip);
}

/* The bad blocks of this mkfs run (sorted, data area only) and, when they
 * overflow the direct slots, the indirect block that lists the rest. */
static _Thread_local filsys_bno_t *mkfs_bad, mkfs_badind;
static _Thread_local uint32_t mkfs_nbad;

/* Inode 1, the bad-block file, as V7's mkfs and badsect leave it: a regular
 * file owning the bad blocks, so no free list ever holds them. */
static void seed_badino(filsys_edition_t *fs, uint32_t mode) {
    uint8_t ib[V7_MAXBSIZE] = {0};
    filsys_inode_t ip;
    memset(&ip, 0, sizeof ip);
    ip.ino = fs->desc.badino;
    ip.mode = mode;
    ip.size = (uint64_t)mkfs_nbad * fs->desc.bsize;
    uint32_t nd = fs->desc.ndaddr;
    for (uint32_t i = 0; i < mkfs_nbad && i < nd; i++)
        ip.addr[i] = mkfs_bad[i];
    if (mkfs_nbad > nd) {
        memset(ib, 0, fs->desc.bsize);
        for (uint32_t i = nd; i < mkfs_nbad; i++)
            v7_ind_put(fs, ib, i - nd, mkfs_bad[i]);
        fs->desc.ops->write_block(fs, mkfs_badind, ib);
        ip.addr[nd] = mkfs_badind;
    }
    fs->desc.ops->inode->write_inode(fs, fs->desc.badino, &ip);
}

static uint32_t seed_v7(filsys_edition_t *fs)
{
    /* inode 1: the bad-block file, as V7's mkfs writes */
    seed_badino(fs, fs->desc.ifreg);

    seed_root(fs);
    return 2;
}

static uint32_t seed_v6(filsys_edition_t *fs) {
    uint8_t db[V6_BSIZE] = {0};
    filsys_inode_t ip;

    /* root (inode 1): "." and ".." point at the root itself */
    filsys_bno_t bno;
    fs->desc.alloc->balloc(fs, &bno);
    memset(db, 0, V6_BSIZE);
    bo_put16le(db, V6_ROOTINO);
    memcpy(db + 2, ".", 1);
    bo_put16le(db + 16, V6_ROOTINO);
    memcpy(db + 18, "..", 2);
    fs->desc.ops->write_block(fs, bno, db);

    memset(&ip, 0, sizeof ip);
    ip.ino = V6_ROOTINO;
    ip.mode = V6_IALLOC | V6_IFDIR | 0777;
    ip.nlink = 2;
    ip.size = 32;
    ip.addr[0] = bno;
    fs->desc.ops->inode->write_inode(fs, V6_ROOTINO, &ip);
    return 1;
}

/* bsd211_dirsiz lives in v7fs.h: mkfs and the directory codec must encode
 * records identically. */

/* One of RetroBSD's directory records (a 32-bit inode number, reclen,
 * namlen and the NUL-padded name); its length. */
static uint32_t retro_dirent(uint8_t *d, uint32_t ino, uint32_t reclen, const char *name) {
    size_t len = strlen(name);
    uint32_t need = (uint32_t)(8 + len + 1 + 3) & ~3u;
    bo_put32le(d, ino);
    bo_put16le(d + 4, (uint16_t)(reclen ? reclen : need));
    bo_put16le(d + 6, (uint16_t)len);
    memcpy(d + 8, name, len);
    return need;
}

/* RetroBSD, as its fsutil makes it: the empty inode 1, lost+found and the
 * root.  No swap area. */
static uint32_t seed_retrobsd(filsys_edition_t *fs) {
    uint8_t lf[BSD211_BSIZE] = {0};
    uint8_t rd[BSD211_BSIZE] = {0};
    filsys_inode_t ip;

    seed_badino(fs, BSD211_IFREG);

    filsys_bno_t lfb, rb;
    fs->desc.alloc->balloc(fs, &lfb);
    uint32_t off = retro_dirent(lf, BSD211_LOSTFOUNDINO, 0, ".");
    retro_dirent(lf + off, BSD211_ROOTINO, BSD211_BSIZE - off, "..");
    fs->desc.ops->write_block(fs, lfb, lf);
    memset(&ip, 0, sizeof ip);
    ip.ino = BSD211_LOSTFOUNDINO;
    ip.mode = BSD211_IFDIR | 0777;
    ip.nlink = 2;
    ip.size = BSD211_BSIZE;
    ip.addr[0] = lfb;
    fs->desc.ops->inode->write_inode(fs, BSD211_LOSTFOUNDINO, &ip);

    fs->desc.alloc->balloc(fs, &rb);
    off = retro_dirent(rd, BSD211_ROOTINO, 0, ".");
    off += retro_dirent(rd + off, BSD211_ROOTINO, 0, "..");
    retro_dirent(rd + off, BSD211_LOSTFOUNDINO, BSD211_BSIZE - off, "lost+found");
    fs->desc.ops->write_block(fs, rb, rd);
    ip.ino = BSD211_ROOTINO;
    ip.nlink = 3;
    ip.addr[0] = rb;
    fs->desc.ops->inode->write_inode(fs, BSD211_ROOTINO, &ip);
    return 3;
}

static uint32_t seed_bsd211(filsys_edition_t *fs) {
    uint8_t lf[BSD211_BSIZE] = {0};
    uint8_t rd[BSD211_BSIZE] = {0};
    filsys_inode_t ip;

    /* inode 1: reserved (a regular file), as BSD's mkfs writes; it holds
     * the bad blocks */
    seed_badino(fs, BSD211_IFREG);

    /* lost+found (inode 3): two 512-byte directory blocks */
    filsys_bno_t lfb;
    fs->desc.alloc->balloc(fs, &lfb);
    memset(lf, 0, (BSD211_BSIZE));
    bo_put16le(lf + 0, BSD211_LOSTFOUNDINO);
    bo_put16le(lf + 2, (uint16_t)bsd211_dirsiz(1));
    bo_put16le(lf + 4, 1);
    lf[6] = '.';
    bo_put16le(lf + 8, BSD211_ROOTINO);
    bo_put16le(lf + 10, (uint16_t)(BSD211_DIRBLKSIZ - 8));
    bo_put16le(lf + 12, 2);
    lf[14] = '.'; lf[15] = '.';
    bo_put16le(lf + BSD211_DIRBLKSIZ + 2, (uint16_t)BSD211_DIRBLKSIZ);
    fs->desc.ops->write_block(fs, lfb, lf);

    memset(&ip, 0, sizeof ip);
    ip.ino = BSD211_LOSTFOUNDINO;
    ip.mode = BSD211_IFDIR | 0777;
    ip.nlink = 2;
    ip.size = BSD211_DIRBLKSIZ * 2;
    ip.addr[0] = lfb;
    fs->desc.ops->inode->write_inode(fs, BSD211_LOSTFOUNDINO, &ip);

    /* root (inode 2): ".", "..", "lost+found" */
    filsys_bno_t rb;
    fs->desc.alloc->balloc(fs, &rb);
    memset(rd, 0, (BSD211_BSIZE));
    uint32_t off = 0;
    bo_put16le(rd + off, BSD211_ROOTINO);
    bo_put16le(rd + off + 2, (uint16_t)bsd211_dirsiz(1));
    bo_put16le(rd + off + 4, 1);
    rd[off + 6] = '.';
    off += bsd211_dirsiz(1);
    bo_put16le(rd + off, BSD211_ROOTINO);
    bo_put16le(rd + off + 2, (uint16_t)bsd211_dirsiz(2));
    bo_put16le(rd + off + 4, 2);
    rd[off + 6] = '.'; rd[off + 7] = '.';
    off += bsd211_dirsiz(2);
    bo_put16le(rd + off, BSD211_LOSTFOUNDINO);
    bo_put16le(rd + off + 2, (uint16_t)(BSD211_DIRBLKSIZ - off));
    bo_put16le(rd + off + 4, 10);
    memcpy(rd + off + 6, "lost+found", 10);
    fs->desc.ops->write_block(fs, rb, rd);

    memset(&ip, 0, sizeof ip);
    ip.ino = BSD211_ROOTINO;
    ip.mode = BSD211_IFDIR | 0777;
    ip.nlink = 3;
    ip.size = BSD211_DIRBLKSIZ;
    ip.addr[0] = rb;
    fs->desc.ops->inode->write_inode(fs, BSD211_ROOTINO, &ip);
    return 3;
}

/* s_isize is a 16-bit field, but where a volume has no boot block. */
static uint32_t isize_mask(const filsys_edition_t *fs) {
    return fs->desc.no_boot ? ~0u : 0xFFFFu;
}

static int mkfs_common(filsys_edition_t *fs, const struct mkfs_fmt *fmt,
                       filsys_bno_t blocks, const void *boot) {
    uint8_t sb[V7_MAXBSIZE] = {0};
    uint8_t zb[V7_MAXBSIZE] = {0};
    uint32_t ipb = fs->desc.bsize / fs->desc.inode_size;
    fs->readonly = 0;
    fs->isize = fmt->isize(blocks, ipb) & isize_mask(fs);
    fs->fsize = blocks;

    /* The out-of-superblock bitmap's blocks sit at the tail as metadata; work
     * them out up front so data_end (and the checker's data band) exclude them. */
    if (fs->desc.freemap == V8_FREEMAP_BIGMAP) {
        uint32_t bits_per_blk = fs->desc.bsize * 8;
        fs->v8_nblks = (fs->fsize + bits_per_blk - 1) / bits_per_blk;
        fs->v8_blk_start = fs->fsize - fs->v8_nblks;
    }

    if (v7_data_first(fs) >= fs->fsize)
        return fail("%u blocks too small for an i-list of %u blocks\n",
                    blocks, fs->isize);

    /* The in-superblock bitmap holds V8_BITMAP_BITS (30752) data blocks; a
     * larger data area must use the out-of-superblock bigmap (v10 only).  Reject
     * it here rather than write a bitmap the decode side cannot read back. */
    if (fs->desc.freemap == V8_FREEMAP_BITMAP &&
        fs->fsize - fs->isize > V8_BITMAP_BITS)
        return fail("%u-block data area exceeds the %u-block in-superblock bitmap; "
                    "use -g freemap=bigmap (v10) or a smaller volume\n",
                    fs->fsize - fs->isize, (uint32_t)V8_BITMAP_BITS);

    if (boot && pblock(fs, 0, boot))
        return -1;

    /* The superblock starts empty, whatever the disk held: super_write keeps
     * the bytes it does not maintain, so an old file system's would stay
     * (V8's s_fsmnt, which a probe expects to be text).  Xenix and System V
     * carry a magic word at a fixed offset in it (in the edition's byte
     * order); System V also carries s_type naming the block size.  System
     * V's superblock is a 512-byte struct at byte 512, not block 1, whatever
     * the logical block size. */
    {
        memset(sb, 0, V7_MAXBSIZE);
        if (fs->desc.magic)
            fs->desc.bo->put32(sb + fs->desc.magic_off, fs->desc.magic);
        if (fs->desc.dyn_bsize) {
            uint32_t st = fs->desc.bsize == 512 ? V7_SYSV_Fs1b
                        : fs->desc.bsize == 1024 ? V7_SYSV_Fs2b
                        : V7_SYSV_Fs4b;
            fs->desc.bo->put32(sb + fs->desc.magic_off + 4, st);   /* s_type */
            fs->io->write(fs, sb, 512, 512 + (off_t)fs->base);
        } else {
            fs->desc.ops->write_block(fs, v7_superb(fs), sb);
        }
    }

    memset(zb, 0, V7_MAXBSIZE);
    for (uint32_t b = v7_ilist(fs); b < v7_data_first(fs); b++)
        fs->desc.ops->write_block(fs, b, zb);
    if (mkfs_nbad && v7_data_first(fs) + mkfs_nbad + 2 >= fs->desc.ops->data_end(fs))
        return fail("%u bad blocks leave no room for the filesystem\n", mkfs_nbad);

    /* Build the free list by reusing the check driver's salvage op, which
     * applies the per-edition interleave (Coherent maptab / V6 stride / none)
     * against an empty used-block map -- nothing is allocated yet. */
    filsys_bno_t nblk = fs->desc.ops->data_end(fs) - v7_data_first(fs);
    uint8_t *bmap = filsys_alloc(FILSYS_AL_SCRATCH, (size_t)(nblk + 7) / 8, 1);
    if (!bmap)
        return fail("out of memory\n");
    /* The bad blocks, and the indirect block listing them, are used. */
    filsys_bno_t df = v7_data_first(fs);
    if (mkfs_nbad > fs->desc.ndaddr) {
        mkfs_badind = 0;
        for (filsys_bno_t b = df + nblk; b-- > df; ) {
            uint32_t i = 0;
            while (i < mkfs_nbad && mkfs_bad[i] != b)
                i++;
            if (i == mkfs_nbad) {
                mkfs_badind = b;
                break;
            }
        }
        if (!mkfs_badind) {
            filsys_free(FILSYS_AL_SCRATCH, bmap, (size_t)(nblk + 7) / 8);
            return fail("no block left for the bad-block list\n");
        }
        bmap[(mkfs_badind - df) >> 3] |= (uint8_t)(1u << ((mkfs_badind - df) & 7));
    }
    for (uint32_t i = 0; i < mkfs_nbad; i++)
        if (mkfs_bad[i] >= df && mkfs_bad[i] - df < nblk)
            bmap[(mkfs_bad[i] - df) >> 3] |= (uint8_t)(1u << ((mkfs_bad[i] - df) & 7));
    filsys_chkctx_t cx;
    memset(&cx, 0, sizeof cx);
    cx.bmap = bmap;
    cx.nblk = nblk;
    cx.mkfs = 1;
    fs->desc.ops->makefree(fs, &cx);
    filsys_free(FILSYS_AL_SCRATCH, bmap, (size_t)(nblk + 7) / 8);

    /* reserved + root inodes and directories */
    uint32_t used = fmt->seed(fs);

    /* makefree resets the free-inode total; restore it here. */
    fs->fl.tinode = v7_maxinode(fs) - used;
    if (fs->desc.ops->sync(fs))
        return fail("final flush failed\n");

    return 0;
}

/* ---- V1 ------------------------------------------------------------------ */

static _Thread_local uint32_t v1_fsize, v1_maxino, v1_dstart;
static _Thread_local uint8_t  v1_sb[V1_BSIZE * 2];   /* superblock spans blocks 0 and 1 */
static _Thread_local uint32_t v1_imap_off;           /* byte offset of the inode map */

static int v1_balloc(uint32_t *out)
{
    for (uint32_t b = v1_dstart; b < v1_fsize; b++) {
        if (v1_sb[2 + (b >> 3)] & (1u << (b & 7))) {   /* bit=1 free */
            v1_sb[2 + (b >> 3)] &= (uint8_t)~(1u << (b & 7));
            *out = b;
            return 0;
        }
    }
    return fail("out of free space\n");
}

static int v1_iput(filsys_edition_t *fs, uint32_t ino, uint16_t mode, int16_t nlink,
                   uint32_t size, const filsys_bno_t *addr) {
    uint8_t ib[V1_BSIZE] = {0};
    filsys_bno_t bno = v1_itod(ino);
    uint32_t off = v1_itoo(ino);
    if (fs->io->read(fs, ib, V1_BSIZE, (off_t)bno * V1_BSIZE + (off_t)fs->base))
        return fail("read error at inode block %u\n", bno);

    uint8_t *ip = ib + off * V1_INODESZ;
    memset(ip, 0, V1_INODESZ);
    bo_me.put16(ip + 0, mode);
    ip[2] = (uint8_t)nlink;
    /* i_uid = 0 */
    bo_me.put16(ip + 4, (uint16_t)size);
    for (int i = 0; i < V1_NIADDR; i++)
        bo_me.put16(ip + 6 + 2 * i, (uint16_t)addr[i]);
    bo_me.put32(ip + 22, (uint32_t)time(NULL) * 60u);   /* ctime (60ths) */
    bo_me.put32(ip + 26, (uint32_t)time(NULL) * 60u);   /* mtime (60ths) */

    return pblock(fs, bno, ib);
}

/* Largest volume a V1 superblock can describe: the free-block and inode
 * bitmaps must both fit in the two-block (1024-byte) superblock. */
static uint32_t v1_max_fsize(void)
{
    for (uint32_t n = 0; ; n++) {
        uint32_t freemap_bytes = (n + 7) / 8;
        if (freemap_bytes & 1)
            freemap_bytes++;
        uint32_t maxino = n / 4;
        if (maxino < 48)
            maxino = 48;
        maxino = (maxino + 15) & ~15u;
        if (2 + freemap_bytes + 2 + maxino / 8 > V1_BSIZE * 2)
            return n - 1;
    }
}

static int mkfs_v1(filsys_edition_t *fs, filsys_bno_t blocks) {
    uint8_t zb[V1_BSIZE] = {0};
    uint8_t db[V1_BSIZE] = {0};
    /* V1's free map and inode-map size fields are 16-bit words, so the maps
     * (and the filesystem they describe) are a whole number of words: round the
     * volume up to a multiple of 16 blocks, so fsize = freemap_bytes * 8. */
    v1_fsize = (blocks + 15) & ~15u;
    if (v1_fsize > v1_max_fsize())
        return fail("v1: maximum filesystem size is %u blocks (superblock free map)\n",
                    v1_max_fsize());

    uint32_t freemap_bytes = v1_fsize / 8;

    /* ~1 inode per 4 blocks, minimum 48 (so root inode 41 exists), a multiple
     * of 16 so the inode-map byte count is even. */
    v1_maxino = v1_fsize / 4;
    if (v1_maxino < 48)
        v1_maxino = 48;
    v1_maxino = (v1_maxino + 15) & ~15u;
    uint32_t inodemap_bytes = v1_maxino / 8;

    v1_dstart = (v1_maxino + 31) / 16 + 1;
    if (v1_dstart >= v1_fsize)
        return fail("%u blocks too small\n", blocks);

    v1_imap_off = 2 + freemap_bytes + 2;
    if (v1_imap_off + inodemap_bytes > sizeof(v1_sb))
        return fail("superblock overflow\n");

    memset(v1_sb, 0, sizeof(v1_sb));
    bo_me.put16(v1_sb + 0, (uint16_t)freemap_bytes);
    bo_me.put16(v1_sb + 2 + freemap_bytes, (uint16_t)inodemap_bytes);

    /* free map: data blocks are free (bit=1) */
    for (uint32_t b = v1_dstart; b < v1_fsize; b++)
        v1_sb[2 + (b >> 3)] |= (uint8_t)(1u << (b & 7));

    /* inode map: all free (0); root inode 41 is used (bit 0 = 1) */
    v1_sb[v1_imap_off] |= 1u;

    if (pblock(fs, 0, v1_sb) || pblock(fs, 1, v1_sb + V1_BSIZE))
        return -1;

    /* zero the i-list: blocks 2 .. v1_dstart-1 */
    memset(zb, 0, V1_BSIZE);
    for (uint32_t b = 2; b < v1_dstart; b++)
        if (pblock(fs, b, zb))
            return -1;

    /* root directory: inode 41, "." and ".." (10-byte entries) */
    uint32_t rb = 0;   /* set by v1_balloc; the init defeats a -Wmaybe-uninitialized
                         * false positive when mkfs_v1 is inlined into filsys_mkfs */
    if (v1_balloc(&rb))
        return -1;
    memset(db, 0, V1_BSIZE);
    bo_me.put16(db + 0, V1_ROOTINO);
    memcpy(db + 2, ".", 1);
    bo_me.put16(db + V1_DIRENTSZ, V1_ROOTINO);
    memcpy(db + V1_DIRENTSZ + 2, "..", 2);
    if (pblock(fs, rb, db))
        return -1;

    filsys_bno_t addr[V1_NIADDR] = {0};
    addr[0] = rb;
    uint16_t mode = V1_IALLOC | V1_IFDIR | V1_IREAD | V1_IWRITE | V1_IEXEC | V1_OREAD;
    if (v1_iput(fs, V1_ROOTINO, mode, 2, 2 * V1_DIRENTSZ, addr))
        return -1;

    /* persist the superblock (the free map changed when the root block was
     * allocated) */
    if (pblock(fs, 0, v1_sb) || pblock(fs, 1, v1_sb + V1_BSIZE))
        return -1;

    fs->fsize = v1_fsize;
    return 0;
}

/* ---- PDP-7 --------------------------------------------------------------- */

static _Thread_local uint32_t p7_pool[P7_NBLOCKS];   /* free data-block pool */
static _Thread_local uint32_t p7_nfree;
static _Thread_local uint32_t p7_free_count;         /* free blocks listed in the free list */
static _Thread_local const word_codec_t *p7_wc;   /* the codec being written */

static int p7_pblock(filsys_edition_t *fs, filsys_bno_t bno, const uint32_t *words) {
    uint8_t raw[P7_MAXBLOCKBYTES] = {0};
    for (uint32_t i = 0; i < P7_WSIZE; i++)
        p7_wc->put(raw, i, words[i]);
    /* The image is the bare filesystem surface (surface 1), so block 0 of the
     * filesystem is byte 0 of the file -- the same "-o offset=" convention as
     * every other edition. */
    off_t pos = (off_t)bno * (off_t)p7_wc->block_bytes;
    if (fs->io->write(fs, raw, p7_wc->block_bytes, pos + (off_t)fs->base))
        return fail("write error at block %u\n", bno);
    return 0;
}

static int p7_take_free(uint32_t *out)
{
    if (p7_nfree == 0)
        return fail("out of free space\n");
    *out = p7_pool[--p7_nfree];
    return 0;
}

/* Build the free-list chain: each free-list block holds nine free block
 * numbers (words 1..9) and a next pointer (word 0).  The free-list blocks
 * themselves are drawn from the pool, so they are not returned as free. */
static int p7_build_freelist(filsys_edition_t *fs, filsys_bno_t *head) {
    uint32_t words[P7_WSIZE] = {0};
    uint32_t h = 0;
    p7_free_count = 0;
    while (p7_nfree > 0) {
        uint32_t fb;
        if (p7_take_free(&fb))
            return -1;
        p7_free_count++;           /* the node block itself is free */
        memset(words, 0, sizeof words);
        words[0] = h;
        for (int i = 1; i <= 9 && p7_nfree > 0; i++) {
            uint32_t f;
            if (p7_take_free(&f))
                return -1;
            words[i] = f;
            p7_free_count++;
        }
        if (p7_pblock(fs, fb, words))
            return -1;
        h = fb;
    }
    *head = h;
    return 0;
}

static int mkfs_pdp7(filsys_edition_t *fs, const word_codec_t *word) {
    uint32_t empty[P7_WSIZE] = {0};
    uint32_t sb[P7_WSIZE] = {0};
    uint32_t z[P7_WSIZE] = {0};
    uint32_t ib[P7_WSIZE] = {0};
    /* The RB09 fixed-head disk has one valid geometry (8000 blocks/surface);
     * there is no size to choose.  We write the bare filesystem surface (one
     * surface, not the full two-surface disk), so block 0 is byte 0. */
    p7_wc = word;

    /* free data blocks: 712 .. 6399 (the kernel area 6400..7999 is reserved) */
    p7_nfree = 0;
    for (uint32_t b = 712; b <= 6399; b++)
        p7_pool[p7_nfree++] = b;

    /* root directory data block, drawn before the free list is built */
    uint32_t rb;
    if (p7_take_free(&rb))
        return -1;
    memset(empty, 0, sizeof empty);
    if (p7_pblock(fs, rb, empty))
        return -1;

    filsys_bno_t head;
    if (p7_build_freelist(fs, &head))
        return -1;

    /* superblock: block 0 word 0 = free-list head */
    memset(sb, 0, sizeof sb);
    sb[0] = (uint32_t)head;
    if (p7_pblock(fs, 0, sb))
        return -1;

    /* zero the i-list: blocks 2 .. 711 */
    memset(z, 0, sizeof z);
    for (uint32_t b = P7_FIRSTINOBLK; b < P7_FIRSTINOBLK + P7_NINOBLKS; b++)
        if (p7_pblock(fs, b, z))
            return -1;

    /* root "dd" directory: inode 4 (I_DIRECTORY, owner rw / world r) */
    uint32_t ino_block = p7_itod(P7_ROOTINO);
    uint32_t ino_off   = p7_itoo(P7_ROOTINO);
    memset(ib, 0, sizeof ib);
    ib[ino_off + 0]  = P7_IUSED | P7_IDIR | P7_IOREAD | P7_IOWRITE | P7_IWREAD;
    ib[ino_off + 1]  = rb;          /* first (only) disk pointer */
    ib[ino_off + 8]  = 0;           /* uid */
    ib[ino_off + 9]  = P7_MAXWORD;  /* nlink = -1 */
    ib[ino_off + 10] = 0;           /* size (empty) */
    ib[ino_off + 11] = 1;           /* uniq */
    if (p7_pblock(fs, ino_block, ib))
        return -1;

    fs->fsize = P7_NBLOCKS;
    return 0;
}

/* ---- dispatcher ----------------------------------------------------------- */

static int mkfs_run(int edition, const filsys_io_t *io, int fd, uint64_t base,
                    const filsys_mkfs_opts_t *opts, uint64_t *written);

static int cmp_bno(const void *a, const void *b)
{
    filsys_bno_t x = *(const filsys_bno_t *)a, y = *(const filsys_bno_t *)b;
    return x < y ? -1 : x > y;
}

/* The bad blocks: opts->bad, and with opts->scan every block of the volume
 * that cannot be read (as mke2fs -c runs badblocks).  A bad block where the
 * boot block, superblock or i-list must go is fatal, as it was to V7's mkfs;
 * a data block goes into the bad-block inode.  Sets mkfs_bad/mkfs_nbad. */
static int bad_list(filsys_edition_t *fs, const struct mkfs_fmt *hook,
                    const filsys_mkfs_opts_t *opts) {
    uint8_t buf[V7_MAXBSIZE] = {0};
    filsys_bno_t blocks = opts->blocks;
    uint32_t cap = opts->nbad + (opts->scan ? 64 : 0);
    if (!opts->nbad && !opts->scan)
        return 0;
    if (!fs->desc.badino)
        return fail("this edition has no bad-block inode for a bad-block list\n");
    mkfs_bad = filsys_alloc(FILSYS_AL_SCRATCH, (size_t)(cap ? cap : 1) * sizeof *mkfs_bad, 1);
    if (!mkfs_bad)
        return fail("out of memory\n");
    mkfs_nbad = 0;
    for (uint32_t i = 0; i < opts->nbad; i++)
        mkfs_bad[mkfs_nbad++] = opts->bad[i];
    if (opts->scan) {
        for (uint32_t b = 0; b < blocks; b++) {
            if (fs->io->read(fs, buf, fs->desc.bsize,
                             (off_t)b * fs->desc.bsize + (off_t)fs->base) == 0)
                continue;
            if (mkfs_nbad == cap) {
                filsys_bno_t *n = filsys_alloc(FILSYS_AL_SCRATCH, (size_t)cap * 2 * sizeof *n, 1);
                if (!n)
                    return fail("out of memory\n");
                memcpy(n, mkfs_bad, (size_t)cap * sizeof *n);
                filsys_free(FILSYS_AL_SCRATCH, mkfs_bad, (size_t)cap * sizeof *n);
                mkfs_bad = n;
                cap *= 2;
            }
            mkfs_bad[mkfs_nbad++] = b;
        }
    }
    qsort(mkfs_bad, mkfs_nbad, sizeof *mkfs_bad, cmp_bno);
    uint32_t n = 0;
    for (uint32_t i = 0; i < mkfs_nbad; i++)
        if (n == 0 || mkfs_bad[n - 1] != mkfs_bad[i])
            mkfs_bad[n++] = mkfs_bad[i];
    mkfs_nbad = n;
    /* where the data area starts: the i-list size the hook will choose */
    uint32_t ipb = fs->desc.bsize / fs->desc.inode_size;
    uint32_t saved = fs->isize;
    fs->isize = hook->isize(blocks, ipb) & isize_mask(fs);
    filsys_bno_t df = v7_data_first(fs);
    fs->isize = saved;
    for (uint32_t i = 0; i < mkfs_nbad; i++) {
        if (mkfs_bad[i] >= blocks)
            return fail("bad block %u is past the end of the filesystem (%u blocks)\n",
                        mkfs_bad[i], blocks);
        if (mkfs_bad[i] < df)
            return fail("bad block %u is in the boot block, superblock or i-list "
                        "(blocks 0-%u): no filesystem can be made here\n",
                        mkfs_bad[i], df - 1);
    }
    if (mkfs_nbad > fs->desc.ndaddr + fs->desc.nindir)
        return fail("%u bad blocks: the bad-block inode holds at most %u\n",
                    mkfs_nbad, fs->desc.ndaddr + fs->desc.nindir);
    return 0;
}

/* Every failure, early or late, reports through *errmsg. */
int filsys_mkfs(int edition, const filsys_io_t *io, int fd, uint64_t base,
                const filsys_mkfs_opts_t *opts, uint64_t *written,
                const char **errmsg)
{
    mkfs_errbuf[0] = '\0';
    *written = 0;
    int rc = mkfs_run(edition, io, fd, base, opts, written);
    if (errmsg)
        *errmsg = rc ? mkfs_errbuf : NULL;
    return rc;
}

static int mkfs_run(int edition, const filsys_io_t *io, int fd, uint64_t base,
                    const filsys_mkfs_opts_t *opts, uint64_t *written) {
    filsys_edition_t fs_store = {0};
    filsys_edition_t *fs = &fs_store;
    memset(fs, 0, sizeof *fs);
    fs->desc = filsys_getformat(edition);
    fs->io = io;
    fs->fd = fd;
    fs->base = base;
    /* s_m/s_n, 0 meaning the edition's default: V7 and 32V mkfs write 3 and 500
     * (their mkfs.c, f_m and f_n), Coherent's base floppies 1 and 1.  System V
     * keeps them in s_dinfo[0..1], the gap and cylinder in 512-byte sectors:
     * its mkfs's STEPSIZE and CYLSIZE, 7 and 400, unless given (mkfs -S on a
     * UNIX PC disk gives the 3B1's own, from the label). */
    fs->m = opts->m ? opts->m : v7_spaced(&fs->desc) ? fs->desc.mkfs_m
          : v7_icheck_edition(fs) ? 3 : sysv_dinfo_edition(fs) ? 7 : 1;
    fs->n = opts->n ? opts->n : v7_spaced(&fs->desc) ? fs->desc.mkfs_n
          : v7_icheck_edition(fs) ? 500 : sysv_dinfo_edition(fs) ? 400 : 1;
    if (v7_spaced(&fs->desc)) {
        /* their mkfs.c's rule for -m and -n */
        if (fs->n >= fs->desc.mkfs_max)
            fs->n = fs->desc.mkfs_max;
        if (fs->m > fs->n)
            fs->m = fs->desc.mkfs_max > 1 ? 3 : 1;      /* RetroBSD: no spacing */
    }
    if (opts->via) {
        /* A slice of a labelled disk: write through its transport, at bytes
         * of the slice. */
        fs->io = opts->via->io;
        fs->fd = opts->via->fd;
        fs->io_state = opts->via->io_state;
        fs->base = 0;
    }

    /* NeXT's machines are big-endian */
    if (opts->flavor == FILSYS_FLAVOR_NEXTSTEP)
        fs->desc.bo = &bo_be;
    if (opts->arch) {
        const char *awhy = NULL;
        if (filsys_arch_layout(&fs->desc, opts->arch, &awhy))
            return fail("arch '%s': %s\n", opts->arch, awhy);
    }
    if (opts->geom) {
        const char *gerr = NULL;
        if (filsys_apply_geom(&fs->desc, edition, opts->geom, &gerr))
            return fail("%s\n", gerr ? gerr : "bad geometry");
    }
    if (edition == FILSYS_UFS1 || edition == FILSYS_UFS2) {
        /* blocks are 512-byte sectors here; -B is the file system's own */
        if (opts->geom || opts->boot || opts->nbad || opts->scan)
            return fail("%s takes no geometry, boot block or bad-block list\n",
                        fs->desc.name);
        if (opts->via && (uint64_t)opts->blocks * 512 > opts->via->imgsize)
            return fail("the volume does not fit in the slice\n");
        const char *why = NULL;
        int frc = ffs_mkfs(fs, opts->blocks, opts->bsize, opts->flavor, &why);
        filsys_scratch_free(fs);   /* a volume being made has no close */
        if (frc)
            return fail("%s\n", why ? why : "cannot make the file system");
        *written = (uint64_t)opts->blocks * 512;
        return 0;
    }
    if (opts->bsize) {
        if (!fs->desc.dyn_bsize)
            return fail("block size is System-V-only\n");
        if (opts->bsize != 512 && opts->bsize != 1024 && opts->bsize != 2048)
            return fail("bad block size %u (want 512, 1024 or 2048)\n", opts->bsize);
        fs->desc.bsize = opts->bsize;
        fs->desc.nindir = opts->bsize / fs->desc.daddr_wid;
    }

    int rc;
    if (filsys_fl_alloc(fs, &fs->desc))
        return fail("out of memory\n");
    if (edition == FILSYS_PDP7) {
        if (opts->blocks != 0)
            return fail("pdp7: size is fixed by the RB09 geometry (8000 blocks/surface)\n");
        if (opts->packing && !(fs->desc.word = filsys_word_codec_by_name(opts->packing)))
            return fail("unknown packing '%s'\n", opts->packing);
        if (opts->via && (uint64_t)P7_NBLOCKS * fs->desc.word->block_bytes > opts->via->imgsize)
            return fail("the PDP-7 surface does not fit in the slice (%llu bytes)\n",
                        (unsigned long long)opts->via->imgsize);
        rc = mkfs_pdp7(fs, fs->desc.word);
        *written = (uint64_t)P7_NBLOCKS * fs->desc.word->block_bytes;
    } else if (edition == FILSYS_V1) {
        filsys_bno_t blocks = opts->blocks;
        if (!blocks && opts->via) {     /* the largest volume that fits */
            uint64_t fit = opts->via->imgsize / V1_BSIZE & ~(uint64_t)15;
            if (fit > v1_max_fsize())
                fit = v1_max_fsize();
            blocks = fit ? (filsys_bno_t)fit : 16;    /* none: say so below */
        }
        uint64_t need = (uint64_t)((blocks + 15) & ~15u) * V1_BSIZE;
        if (opts->via && need > opts->via->imgsize)
            return fail("%u blocks do not fit in the slice (%llu bytes)\n",
                        blocks, (unsigned long long)opts->via->imgsize);
        rc = mkfs_v1(fs, blocks);
        *written = (uint64_t)fs->fsize * V1_BSIZE;
    } else {
        const struct mkfs_fmt v7_hook = { isize_v7, seed_v7 };
        const struct mkfs_fmt v6_hook = { isize_v6, seed_v6 };
        const struct mkfs_fmt v8_hook = { isize_v8, seed_v7 };
        const struct mkfs_fmt bsd211_hook = { isize_v7, seed_bsd211 };
        const struct mkfs_fmt retro_hook = { isize_retrobsd, seed_retrobsd };
        const struct mkfs_fmt sysv_hook = { isize_sysv, seed_v7 };
        const struct mkfs_fmt *hook =
            (edition == FILSYS_V6) ? &v6_hook :
            (edition == FILSYS_BSD211) ? &bsd211_hook :
            (edition == FILSYS_RETROBSD) ? &retro_hook :
            (edition == FILSYS_V8 || edition == FILSYS_V9 || edition == FILSYS_V10) ? &v8_hook :
            (edition == FILSYS_SVR2 || edition == FILSYS_SVR4) ? &sysv_hook :
            &v7_hook;
        if (opts->via &&
            (uint64_t)opts->blocks * fs->desc.bsize > opts->via->imgsize)
            return fail("%u blocks do not fit in the slice (%llu bytes)\n",
                        opts->blocks, (unsigned long long)opts->via->imgsize);
        if (opts->boot && fs->desc.no_boot)
            return fail("%s has no boot block: its superblock is block 0\n",
                        fs->desc.name);
        rc = bad_list(fs, hook, opts);
        if (rc == 0)
            rc = mkfs_common(fs, hook, opts->blocks, opts->boot);
        filsys_free(FILSYS_AL_SCRATCH, mkfs_bad,
                    (size_t)(mkfs_nbad ? mkfs_nbad : 1) * sizeof *mkfs_bad);
        mkfs_bad = NULL;
        mkfs_nbad = 0;
        *written = (uint64_t)fs->fsize * fs->desc.bsize;
    }

    /* mkfs_common builds the free space by reusing the check driver's salvage
     * op, which for the V8-family bitmap editions heap-allocates fs->v8_bits.
     * A freshly made fs has no close path to free it, so release it here. */
    filsys_free(FILSYS_AL_MOUNT, fs->v8_bits, (size_t)(fs->v8_nbits + 7) / 8);
    filsys_fl_free(fs);

    return rc;
}

/* ---- a volume in an image file or device --------------------------------- */

int filsys_flavor_by_name(const char *name) {
    static const struct { const char *name; int flavor; } t[] = {
        { "44bsd", FILSYS_FLAVOR_44BSD },         { "openbsd", FILSYS_FLAVOR_OPENBSD },
        { "netbsd", FILSYS_FLAVOR_NETBSD },       { "freebsd", FILSYS_FLAVOR_FREEBSD },
        { "freebsd22", FILSYS_FLAVOR_FREEBSD22 }, { "freebsd45", FILSYS_FLAVOR_FREEBSD45 },
        { "nextstep", FILSYS_FLAVOR_NEXTSTEP },
    };
    for (size_t i = 0; i < sizeof t / sizeof t[0]; i++)
        if (!strcmp(name, t[i].name))
            return t[i].flavor;
    return 0;
}

/* The flavour of the BSD this program runs on, for a UFS volume made with none
 * named; anywhere else OpenBSD's (0 stands for that).  DragonFly keeps FreeBSD
 * 4.5's form, and has no UFS2. */
static int host_flavor(int edition) {
#if defined(__FreeBSD__) || defined(__FreeBSD_kernel__)
    (void)edition;
    return FILSYS_FLAVOR_FREEBSD;
#elif defined(__NetBSD__)
    (void)edition;
    return FILSYS_FLAVOR_NETBSD;
#elif defined(__OpenBSD__)
    (void)edition;
    return FILSYS_FLAVOR_OPENBSD;
#elif defined(__DragonFly__)
    return edition == FILSYS_UFS1 ? FILSYS_FLAVOR_FREEBSD45 : 0;
#else
    (void)edition;
    return 0;
#endif
}

static int refused(const char **why, int how, const char *fmt, ...) {
    char *buf = filsys_text(FILSYS_TEXT_MAKE);
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, FILSYS_TEXT_LEN, fmt, ap);
    va_end(ap);
    *why = buf;
    return how;
}

/* A block device can't be resized (ftruncate returns EINVAL); its size is fixed
 * by the device itself.  Only grow a regular-file image. */
static int is_regular(int fd) {
    struct stat st;
    return fstat(fd, &st) == 0 && S_ISREG(st.st_mode);
}

/* A slice of a labelled disk: the label says where it is and how long; the
 * image is not grown, and the size defaults to the slice. */
static int make_slice(int edition, const char *path, int slice, const char *label,
                      filsys_mkfs_opts_t *o, filsys_edition_t *ed, filsys_label_t *lab,
                      const char **why) {
    int fd = open(path, O_RDWR);
    if (fd < 0)
        return refused(why, FILSYS_MKFS_IMAGE, "%s: %s", path, strerror(errno));
    filsys_desc_t fmt = filsys_getformat(edition);
    ed->fd = fd;
    ed->io = &filsys_io_file;
    ed->label = label;
    const char *lwhy = NULL;
    int rc = FILSYS_MKFS_IMAGE;
    if (filsys_label_bind(ed, slice, &lwhy)) {
        refused(why, rc, "%s: slice %d: %s", path, slice, lwhy ? lwhy : "cannot open");
    } else {
        /* V1's default is not the slice's size: the library picks it */
        uint32_t bsize = o->bsize && !fmt.is_ufs ? o->bsize : fmt.bsize;
        if (o->blocks == 0 && !fmt.word && edition != FILSYS_V1)
            o->blocks = (uint32_t)(ed->imgsize / bsize);
        /* On a UNIX PC disk the 3B1's mkfs -a takes the free list's spacing
         * from the label (its mkfsdflt): a gap of 1, 2 on a floppy, and the
         * cylinder's data sectors, (sectors per track, even) times heads. */
        if (filsys_label_read(fd, label, lab, &lwhy) == 0 && !strcmp(lab->kind, "unixpc")) {
            if (o->m == 0)
                o->m = lab->floppy ? 2 : 1;
            if (o->n == 0)
                o->n = (uint16_t)((lab->sects & ~1u) * lab->heads);
        }
        o->via = ed;
        uint64_t written = 0;
        const char *err = NULL;
        rc = filsys_mkfs(edition, &filsys_io_file, fd, 0, o, &written, &err) ? -1 : 0;
        if (rc)
            *why = err;
        o->via = NULL;
        filsys_io_release(ed);
    }
    close(fd);
    return rc;
}

/* A volume at byte `base` of the image: the file is made if it is not there and
 * grown to the volume's size; a device's size is what it is. */
static int make_flat(int edition, const char *path, uint64_t base,
                     filsys_mkfs_opts_t *o, const char **why) {
    filsys_desc_t fmt = filsys_getformat(edition);
    /* UFS counts its size in sectors, whatever its block size */
    uint32_t bsize = o->bsize && !fmt.is_ufs ? o->bsize : fmt.bsize;
    /* the word-addressed PDP-7 has a fixed RB09 geometry: blocks and bsize do
     * not apply, and the packing says how long it is */
    const word_codec_t *word = fmt.word;
    if (word && o->packing && !(word = filsys_word_codec_by_name(o->packing)))
        return refused(why, FILSYS_MKFS_ASKED, "unknown packing '%s'", o->packing);

    int fd = open(path, O_RDWR);
    if (fd < 0 && errno == ENOENT)
        fd = open(path, O_RDWR | O_CREAT, 0666);
    if (fd < 0)
        return refused(why, FILSYS_MKFS_IMAGE, "%s: cannot open/create: %s", path,
                       strerror(errno));

    uint64_t size;
    if (word) {
        size = (uint64_t)P7_NBLOCKS * word->block_bytes;
    } else {
        if (o->blocks == 0) {
            uint64_t sz = 0;
            if (filsys_dev_size(fd, &sz) == 0 && sz >= base + bsize)
                o->blocks = (uint32_t)((sz - base) / bsize);
            if (o->blocks < 16)
                o->blocks = 4000;       /* small usable volume */
        }
        /* A file grows to the size asked; a device cannot, and writes past its
         * end would be lost. */
        uint64_t dsize = 0;
        if (!is_regular(fd) && filsys_dev_size(fd, &dsize) == 0 &&
            (base > dsize || (uint64_t)o->blocks * bsize > dsize - base)) {
            close(fd);
            return refused(why, FILSYS_MKFS_IMAGE,
                           "%s: %llu blocks of %u bytes do not fit on the device",
                           path, o->blocks, bsize);
        }
        size = (uint64_t)o->blocks * bsize;
    }
    if (is_regular(fd) && ftruncate(fd, (off_t)(base + size)) < 0) {
        int e = errno;
        close(fd);
        return refused(why, FILSYS_MKFS_IMAGE, "%s: ftruncate: %s", path, strerror(e));
    }

    uint64_t written = 0;
    const char *err = NULL;
    if (filsys_mkfs(edition, &filsys_io_file, fd, base, o, &written, &err)) {
        *why = err;
        close(fd);
        return -1;
    }
    /* V1 rounds the volume up to a whole word; PDP-7's geometry is fixed, so the
     * actual size can differ from the pre-grown size.  Snap the image to it. */
    if (is_regular(fd) && written && written != base + (uint64_t)o->blocks * bsize &&
        ftruncate(fd, (off_t)(base + written)) < 0) {
        int e = errno;
        close(fd);
        return refused(why, FILSYS_MKFS_IMAGE, "%s: ftruncate: %s", path, strerror(e));
    }
    close(fd);
    return 0;
}

int filsys_mkfs_image(int edition, const char *path, uint64_t base, int slice,
                      const char *label, filsys_mkfs_opts_t *o, const char **why) {
    *why = NULL;
    if (o->flavor == 0 && filsys_getformat(edition).is_ufs)
        o->flavor = host_flavor(edition);
    if (slice == FILSYS_SLICE_NONE)
        return make_flat(edition, path, base, o, why);
    struct { filsys_edition_t ed; filsys_label_t lab; } *b =
        filsys_alloc(FILSYS_AL_SCRATCH, sizeof *b, 1);
    if (!b)
        return refused(why, FILSYS_MKFS_ASKED, "out of memory");
    int rc = make_slice(edition, path, slice, label, o, &b->ed, &b->lab, why);
    filsys_free(FILSYS_AL_SCRATCH, b, sizeof *b);
    return rc;
}
