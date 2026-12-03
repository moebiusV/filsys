/* ops_bsd29.c - rfops table for retro-fuse's bsd29 C API (src/bsd29fs.h). */
#include <stdint.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <time.h>
#include "bsd29fs.h"
#include "rfops.h"
static int mk(uint32_t n, uint32_t i) { struct bsd29fs_flparams p = { .m = 5, .n = 10 }; return bsd29fs_mkfs((uint32_t)n, (uint32_t)i, &p); }
static int en(const char *p, rf_enum_fn f, void *c) { return bsd29fs_enumdir(p, (bsd29fs_enum_dir_funct)f, c); }
static int sd(void) { return bsd29fs_shutdown(); }
static int sy(void) { return bsd29fs_sync(); }
const struct rfops RFOPS = { "bsd29", 1024, bsd29fs_init, sd, mk, bsd29fs_open, bsd29fs_close, bsd29fs_pread, bsd29fs_pwrite, bsd29fs_truncate, bsd29fs_stat, bsd29fs_unlink, bsd29fs_rename, bsd29fs_link, bsd29fs_mknod, bsd29fs_chmod, bsd29fs_mkdir, bsd29fs_rmdir, en, sy, bsd29fs_statfs,
  bsd29fs_symlink, bsd29fs_readlink, bsd29fs_setreuid, bsd29fs_setregid };
