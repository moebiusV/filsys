/* ops_v6.c - rfops table for retro-fuse's v6 C API (src/v6fs.h). */
#include <stdint.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <time.h>
#include "v6fs.h"
#include "rfops.h"
static int mk(uint32_t n, uint32_t i) { struct v6fs_flparams p = { .m = 3, .n = 24 }; return v6fs_mkfs((uint16_t)n, (uint16_t)i, &p); }
static int en(const char *p, rf_enum_fn f, void *c) { return v6fs_enumdir(p, (v6fs_enum_dir_funct)f, c); }
static int sd(void) { return v6fs_shutdown(); }
static int sy(void) { return v6fs_sync(); }
const struct rfops RFOPS = { "v6", 512, v6fs_init, sd, mk, v6fs_open, v6fs_close, v6fs_pread, v6fs_pwrite, v6fs_truncate, v6fs_stat, v6fs_unlink, v6fs_rename, v6fs_link, v6fs_mknod, v6fs_chmod, v6fs_mkdir, v6fs_rmdir, en, sy, v6fs_statfs,
  0, 0, v6fs_setreuid, v6fs_setregid };
