/* ops_v7.c - rfops table for retro-fuse's v7 C API (src/v7fs.h). */
#include <stdint.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <time.h>
#include "v7fs.h"
#include "rfops.h"
static int mk(uint32_t n, uint32_t i) { struct v7fs_flparams p = { .m = 3, .n = 500 }; return v7fs_mkfs((uint32_t)n, (uint32_t)i, &p); }
static int en(const char *p, rf_enum_fn f, void *c) { return v7fs_enumdir(p, (v7fs_enum_dir_funct)f, c); }
static int sd(void) { return v7fs_shutdown(); }
static int sy(void) { return v7fs_sync(); }
const struct rfops RFOPS = { "v7", 512, v7fs_init, sd, mk, v7fs_open, v7fs_close, v7fs_pread, v7fs_pwrite, v7fs_truncate, v7fs_stat, v7fs_unlink, v7fs_rename, v7fs_link, v7fs_mknod, v7fs_chmod, v7fs_mkdir, v7fs_rmdir, en, sy, v7fs_statfs,
  0, 0, v7fs_setreuid, v7fs_setregid };
