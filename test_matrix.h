/* test_matrix.h - what the files of test_matrix share.
 *
 * SPDX-License-Identifier: ISC */
#ifndef TEST_MATRIX_H
#define TEST_MATRIX_H

#include <config.h>
#include "filsys.h"
#include "v7fs.h"
#include "filsys_ops.h"
#include "ffs.h"
#include "pdp7fs.h"
#include "unixpc.h"
#include "unixpc_iv.h"
#include "instrument.h"
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <setjmp.h>
#include <sys/wait.h>

/* One row per format.  Everything here is derived from the shared edition table
 * (filsys_format_nth) and the descriptor: the mkfs block count (0 = the fixed
 * PDP-7 size), the direct-block capacity (ndaddr * bsize -- the byte count at
 * which a write forces large-file/indirect mode), and the size-field ceiling
 * (ops->max_file). */
struct fmt {
    int         edition;
    const char *name;
    int         blocks;
    uint32_t    nblk;      /* ownership-table size: covers the whole data area
                            * (PDP-7's mkfs `blocks` is 0, but its data area runs
                            * to block P7_KDATA, so the two differ) */
    uint64_t    maxfile;
    uint64_t    direct;
    uint32_t    bsize;
    int         iflnk;
};

void ok(const char *what, int cond);
/* A test this platform or edition cannot support is not run, and says so. */
void skip(const char *what, const char *why);
void skip_for(const char *edition, const char *what, const char *why);
/* Create a fresh filesystem image through the library (filsys_mkfs), replacing
 * the old shell-out to ./mkfs.filsys.  `blocks` is the volume size (0 = PDP-7's
 * fixed RB09 geometry); `geom` is an optional V8-family geometry override.
 * Returns 0 on success, -1 on failure (including a mkfs that rejects its
 * arguments).  The image is created (or truncated) to the final written size. */
int mkfs_image(int edition, const char *img, int blocks,
                      const filsys_geom_t *geom);
/* Run a program with no shell between: argv as it stands, its stdout and
 * stderr into `out` (cut to n-1 bytes).  Returns the exit status, or -1. */
int run_argv(const char *const argv[], char *out, size_t n);
/* What tools say.  `cmd` is programs and their arguments, split at blanks and
 * run with no shell between; several are joined by "; " or " && ", and
 * "echo rc=$?" among them notes the status of the one before.  ">/dev/null"
 * drops a program's output; "2>&1" is what happens anyway.  Anything else of a
 * shell's is refused.  stdout and stderr go to a buffer the next call
 * overwrites.  *status, if wanted, is the last exit status, or -1. */
const char *tool_run(const char *cmd, int *status);
const char *tool_says(const char *cmd);
/* Append the whole of `from` to `to`, made if it is not there. */
int append_file(const char *from, const char *to);
/* Give the file n bytes, making it if need be. */
int set_size(const char *path, off_t n);
/* Leave only the last line of s. */
void last_line(char *s);
/* Copy n bytes of one file to another, the rest of the target kept. */
int copy_at(const char *from, off_t at, const char *to, off_t where, size_t n);
/* Run fsck -f and return whether it reports a clean filesystem (no errors, no
 * missing, no duplicate blocks). */
int fsck_is_clean(const char *name, const char *img);
/* Run fsck -f and return whether it reports no duplicate blocks (the aliasing
 * invariant -- leaks are acceptable, but a block in two places is not). */
int fsck_dup_zero(const char *name, const char *img);
/* Open the image read-only, run the in-process integrity check, and classify
 * the report (D = aliasing, B = leak, C = inconsistency, A = clean).  The
 * crash-prefix and fault-injection drivers use this to assert a per-mutator
 * worst-class bound instead of collapsing the report to a boolean; an image
 * that will not open is D (the most severe). */
filsys_fail_class_t classify_image(int edition, const char *img);
/* Run preen (-p -f: reconnect orphans, fix link counts) then salvage (-s:
 * rebuild the free list), then fsck -f; return whether the repaired filesystem
 * is clean.  The two families need different tools: an orphan is a namespace
 * defect (preen), a leaked block is a free-space defect (salvage); running both
 * in this order is safe because salvage roots in the i-list.  Neither exit code
 * is the signal -- preen/salvage exit non-zero when they *find* (and fix). */
int fsck_recover_clean(const char *name, const char *img);
/* Run fsck -f and extract its free-block and free-inode counts (fsck computes
 * both by walking the free list and i-list, independent of any superblock
 * totals).  Returns 0 and sets *fblocks and *finodes, or -1 if it cannot parse the
 * summary line. */
int fsck_free_counts(const char *name, const char *img,
                            uint64_t *fblocks, uint64_t *finodes);
/* Fill one row from the shared table; returns 0 past the end, -1 for a row with
 * no engine, 1 on success. */
int fmt_at(size_t i, struct fmt *out);
/* Crash-consistency: allocator state must reach disk before any reference to an
 * allocated block.  Write a file (allocating blocks and inodes) and, *before*
 * the close that would flush the superblock/bitmap, run fsck: write_inode must
 * have already flushed the allocator, so no block is both free and referenced
 * (dup==0).  Without the fl_dirty flush this fails on every format: the batched
 * superblock leaves the allocated blocks listed free while the inode references
 * them. */
void crash_consistency(void);
/* A write that fails while a block is freed or an inode allocated is reported:
 * fail each write of create and of a truncate long enough to dump free-list
 * blocks, and require an error every time, with a filesystem salvage mends. */
void free_error_tests(void);
void transport_mount_tests(void);
/* st_blocks error channel: an unreadable indirect block must make
 * filsys_stat_ino fail with -EIO, not silently report st_blocks == 0.  Drive
 * the indirect read through the fault-injection transport: count the reads a
 * clean stat performs, then fail the last one (the indirect block is read
 * last, after the inode) and require the error to propagate. */
void stat_blocks_eio(void);
/* The four reproductions from docs/CODE_REVIEW.md, pinned as regressions so
 * the fixes have something to turn green.  Each case makes its own scratch
 * image. */
void review_regressions(void);
extern const char *g_only;      /* FILSYS_ONLY */;
extern const char *g_mut;       /* FILSYS_MUT */;
void fault_test(void);
void crash_prefix_test(void);
void property_sequences(void);
/* Rename semantics: the POSIX type rules and the no-cycle rule.  Deterministic
 * (no fault injection): each rejected operation must return the right errno and
 * leave the filesystem clean.  The cycle rule walks ".." entries, which the
 * PDP-7 backend synthesizes (always pointing at the root, since a real PDP-7
 * directory stores no parent link), so that one check is skipped there. */
void rename_semantics(void);
/* Historical Unix lets the superuser hard-link a directory, so a directory can
 * have several names.  The library must honor that: rmdir of one name only drops
 * a link, it frees the directory when the last name goes away; and a directory
 * must never be linked into its own subtree (a cycle).  PDP-7 is skipped -- its
 * directories store no parent link and its nlink is synthesized. */
void dir_link_semantics(void);
/* Durability loss: a successful shrink whose free-list flush never reaches disk
 * must not alias.  Write a large (multi-chain-reload) file, snapshot the
 * superblock, shrink it, splice the old superblock back (the shrink's bfree
 * flush "never happened"), and require: no aliasing (dup==0 -- the freed blocks
 * are "used but unreferenced", a leak), salvage recovers (errors==0), and the
 * retained half is byte-exact (data integrity, which metadata-only checks miss).
 * Free-list formats keep their cache in block 1; V1's bitmap and PDP-7's
 * free-list head are skipped here. */
void durability_test(void);
/* findfs self-detection: for each edition, mkfs an image and require findfs's
 * *first* line to be that edition's validated hit at offset 0 -- not a rejected
 * near-miss (a 1K-block fs's own bytes also parse as a 512-byte near-miss at
 * byte 512, which must not print first). */
void findfs_self_detect(void);
/* A V7 disk was named PDP-7 after ordinary use: the PDP-7 probe also tries
 * a second RB09 surface, and its root test was two flag bits, which a
 * quarter of random data passes.  A filesystem on surface 1 is at its own
 * offset, not at 0, and a root inode must be a directory's in full. */
void pdp7_misdetect_tests(void);
void pdp7_codec_tests(void);
void test_confusion_matrix(void);
/* V8-family bitmap free-space forms: drive the in-superblock and
 * out-of-superblock bitmaps through write/read/truncate/fsck, the same cycle
 * run() drives for the free-list forms.  This pins the bitmap allocator's
 * balloc/bfree and the bigmap's tail-metadata exclusion (data_end). */
void bitmap_roundtrip(void);
/* The statfs-vs-fsck invariant: for every mkfs-able edition, the free-block and
 * free-inode counts statfs reports must equal what fsck -f computes by walking
 * the free list and i-list.  This catches a format whose on-disk totals are
 * unreadable or unmaintained (e.g. 32V/System III's pack4 superblock), where
 * statfs would silently report zero or a stale count. */
void statfs_fsck_agreement(void);
/* The ownership table + mutation trace (instrument.c) are compiled only with
 * FILSYS_INSTRUMENT; without it every hook is a no-op and there is nothing to
 * assert.  With it, a run of the allocator/directory transitions must leave
 * zero violations: no block handed out twice, none freed while already free.
 * This is the "allocator test on its own" that the crash/fault prefixes only
 * reach indirectly through fsck. */
void instrument_test(void);
/* 2.11BSD directories hold whole 512-byte chunks: entries go into the slack
 * of existing records, the directory grows a chunk at a time, and a removed
 * entry joins the record before it.  The image stays autodetected. */
void bsd211_dir_chunk_test(void);
void bsd211_dir_framing(void);
/* A directory that spans many blocks and is mutated (unlink/rename) between
 * reads must keep a consistent listing: surviving names present, removed names
 * gone, and the longest legal name intact.  This is the area most exposed to
 * the macFUSE non-zero-first-offset readdir behaviour. */
void readdir_randomized(void);
/* A directory has no holes: a block past its last written one, inside its
 * size, does not exist, and reading it is an error (filsys_dir_read), never a
 * block of zeros.  fsck reports it instead of walking the directory to its
 * claimed size (a forged size made the checker read gigabytes of nothing). */
void dir_hole_test(void);
void range_check_test(void);
/* On-disk numbers that size an array or an allocation are checked: the count
 * in a free-list chain block, and a 2.11BSD directory's size. */
void damaged_count_tests(void);
/* disklabel.filsys refuses what it cannot write, and leaves the disk as it
 * found it: no new file, no longer image. */
void disklabel_refusal_tests(void);
/* mkfs.filsys takes a number whole or not at all. */
void mkfs_number_tests(void);
/* tool_out of a command made from a format. */
__attribute__((format(printf, 3, 4)))
void run_fmt(char *out, size_t n, const char *fmt, ...);
/* extract and fsck on holes, and on sizes and block maps no system wrote. */
void damaged_size_tests(void);
void retrobsd_tests(void);
void allocation_order_tests(void);
/* disklabel.filsys -a: the MBR's active partition. */
void active_partition_tests(void);
/* extract.filsys: the tree comes out as it is on the disk, and an image built
 * to write outside the destination does not. */
void extract_tests(void);
/* A repair prompt with end-of-input stdin (a non-tty, e.g. /dev/null or a
 * closed pipe) must decline rather than spin forever re-reading EOF.  Run the
 * query in a child bounded by an alarm: if it regresses into a spin the child
 * dies of SIGALRM and the wait reports it as a failure instead of hanging the
 * whole suite. */
void query_eof_declines(void);
/* The extent-mapping primitive (filsys_bmap_ino): a written block maps to a
 * physical run, an unwritten block is a hole, and the extent clamps at the
 * first transition. */
void bmap_extent(void);
void unixpc_header_tests(void);
void unixpc_badblock_tests(void);
int tool_out(const char *cmd, char *out, size_t n);
void unixpc_fs_tests(void);
void unixpc_rw_tests(void);
void unixpc_image_env(void);
void unixpc_mkfs_tests(void);
/* UNIX PC floppies, made as iv(1M) and fdfmt make them: a description of
 * type FD (usr/lib/iv FDnl, FD10nl, FD18nl, FD19nl) gives 40 cylinders, one or
 * two heads, 8 or 10 sectors, the name "Floppy", no density flag, and slice 1
 * from track 1; fdfmt then runs mkfs on slice 1, which takes a gap of 2.  So
 * disklabel.filsys -t unixpc with a floppy's geometry and no slice, then
 * mkfs -S 1; the floppy is then found and checked with no options. */
void unixpc_floppy_tests(void);
extern uint32_t scan_bad_a, scan_bad_b, scan_bsize;
void icheck_order_tests(void);
/* Linked directories (V7 lets the superuser link a directory, and filsys
 * keeps that; README "Hard-linking a directory").  Such a directory has several
 * names but one "..", and only the parent ".." names counts it.  rename moved
 * ".." to the new parent whatever it named, and lowered the old parent, so a
 * name moved out of a parent ".." did not name left one count high and one low
 * (fsck: "too low: unsafe"); rename over an empty directory that had another
 * name freed it under that name; rmdir of the last name lowered the parent that
 * name was in.  Each case is a script the comparison property test found,
 * shrunk to its last operation, run on every directory format. */
void linked_dir_tests(void);
/* System V's free list (SVR2 and SVR4): mkfs and fsck -s lay it out as the
 * UNIX PC 3.51 mkfs.c and fsck.c do, AT&T's SVR2 code: s_dinfo[0] and [1] are
 * the gap and cylinder in 512-byte sectors (7 and 400 by default, and when
 * fsck finds them invalid); each cylinder is freed every gap-th block, from the
 * end of the disk down, so allocation runs up from the i-list; and mkfs makes
 * one inode for every four blocks. */
void sysv_freelist_tests(void);
void comparison_fix_tests(void);
/* Three finds from the real images in prebsd (2026-12-03). */
void real_image_detect_tests(void);
void mkfs_badblock_tests(void);
/* The clean marks as their kernels keep them, Xenix named files, and the
 * 512-byte Xenix filsys cannot read. */
void sysv_xenix_state_tests(void);
void fsck_badblock_tests(void);
void report_sink_tests(void);
void unixpc_tests(void);
/* FreeBSD refuses a volume whose CGSIZE is over its block size: the header,
 * UFS1's tables, the two maps and one word.  A small block and enough sectors
 * fill a group to the last fragment. */
void test_ufs_cgsize(void);
void test_ufs_flags_by_system(void);
/* OpenBSD's UFS2 flags are where FreeBSD says which check hashes it keeps:
 * whatever flags are set, the volume is OpenBSD's, and writing or repairing
 * it leaves the places of FreeBSD's hashes (superblock 1304, group 132, inode
 * 244) alone. */
void test_ufs2_openbsd_flags_no_hashes(void);
/* OpenBSD's fsck_ffs works the size of a cylinder group out from the
 * superblock (CGSIZE, sys/ufs/ffs/fs.h) and refuses any other: its struct cg is
 * 168 bytes, then a word, the old tables by cylinder (fs_cpg, fs_nrpos) and
 * the two maps.  At a small fragment size a few bytes left out show. */
void test_ufs_openbsd_cgsize(void);
void test_ufs2_check_hashes(void);
/* A UFS1 volume with Solaris's fs_state beside fs_time, in either byte order:
 * findfs names it, offers it read-only, and nothing opens it for writing; the
 * check counts its log's blocks as used. */
void test_ufs_solaris(void);
/* Every system takes its device words apart its own way past a byte each. */
void test_devnum(void);
void test_ufs_root_tells(void);
/* Every tell of every system, as the table in tools/judge/TELLS lists them:
 * a volume made for a system, and then given one mark of another, is named
 * for the system the most tells agree on, and the tells' disagreement shows. */
void test_ufs_tells(void);
/* The cluster length each system's newfs sets, in the default 16K blocks:
 * DragonFly 6.4.2's own root volume carries the freebsd45 pair, 7 and 7. */
void test_ufs_clusters(void);
/* The groups mkfs gives a volume are its system's newfs's.  The figures are from volumes the systems' own newfs made (64 MB, 8K blocks:
 * NetBSD 11's 3968 inodes a group where OpenBSD's form has 4096). */
void test_ufs_group_layout(void);
/* What the walk of the tree finds: directories made on a FreeBSD volume keep
 * their depth, and no other system's do. */
void test_ufs_walk(void);
/* Inode generation numbers: FreeBSD's and OpenBSD's newfs use all 32 bits,
 * NetBSD's never the top one. */
void test_ufs_generations(void);
/* FreeBSD keeps each directory's depth below the root in its inode, one more
 * than its parent's, and its fsck asks to start tracking depths when a
 * directory below the root has 0; the other systems have no such field. */
void test_ufs_dirdepth(void);
/* The old inodes (fs_inodefmt -1, fs_maxsymlinklen 0), which newfs -O 0 makes in OpenBSD to 7.4, NetBSD and
 * DragonFly: findfs names the form 43bsd and the tell is there for every flavour, FreeBSD's too (the tell says
 * which systems can have made it; the volume's other marks then disagree).  A volume with 4.4BSD inodes never
 * says it.  Real volumes of the three systems are judged by tools/judge. */
void test_ufs_43bsd(void);
void test_ufs_last_ncyl(void);
void test_ufs_full_tail(void);
void test_ufs_next_mkfs(void);
void test_ufs_socket_inode(void);
void test_survey(void);
void test_ufs_system_named(void);
void test_ufs_mount_marks(void);
void test_ufs_chflags(void);
void test_ufs_new_generations(void);
void test_write_times(void);
void test_stamp_ranges(void);
void test_ufs2_extattr_blocks(void);

#endif
