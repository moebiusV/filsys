/* ops_bsd211.c - rfops table for retro-fuse's bsd211 C API (src/bsd211fs.h). */
#include <stdint.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <time.h>
#include "bsd211fs.h"
#include "rfops.h"
static int mk(uint32_t n, uint32_t i) { struct bsd211fs_flparams p = { .m = 2, .n = 100 }; return bsd211fs_mkfs((uint32_t)n, (uint32_t)i, &p); }
static int en(const char *p, rf_enum_fn f, void *c) { return bsd211fs_enumdir(p, (bsd211fs_enum_dir_funct)f, c); }
static int sd(void) { return bsd211fs_shutdown(); }
static int sy(void) { return bsd211fs_sync(); }
const struct rfops RFOPS = { "bsd211", 1024, bsd211fs_init, sd, mk, bsd211fs_open, bsd211fs_close, bsd211fs_pread, bsd211fs_pwrite, bsd211fs_truncate, bsd211fs_stat, bsd211fs_unlink, bsd211fs_rename, bsd211fs_link, bsd211fs_mknod, bsd211fs_chmod, bsd211fs_mkdir, bsd211fs_rmdir, en, sy, bsd211fs_statfs,
  bsd211fs_symlink, bsd211fs_readlink, bsd211fs_setreuid, bsd211fs_setregid };
