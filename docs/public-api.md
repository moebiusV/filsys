# The public API for 5.0.0: a proposal

Decided 2027-01-02, the questions at the end answered: options by name,
`filsys_detect()` kept beside the new calls, the structs kept, and the repair
calls published.  The calls are being added; details of each may still change
until the 5.0.0 ABI freeze.

## What the tools take from private headers now

The FUSE frontends take nothing: what they need is in `filsys.h`.  The five
disk tools take this.

| group | names | header | tools |
| --- | --- | --- | --- |
| identify | `filsys_identify_disk`, `filsys_detect_system_name`, `filsys_detect_pdp7_surface`, `filsys_marks`, `filsys_note`, `ffs_systems_text`, `filsys_refuse_tie`, `filsys_unsafe_tie`, `filsys_tell_alike` | `filsys_ops.h`, `ffs.h` | all five |
| open | `filsys_open_disk_system`, `FILSYS_SLICE_NONE`, `filsys_getformat` | `filsys_ops.h`, `v7fs.h` | findfs, extract |
| labels | `filsys_label_t`, `filsys_label_read`, `_write`, `_others`, `_pick`, `_bind`, `_slices`, `_active`, `_iv`, `_iv_name`, `_iv_list`, `_kind_known`, `_incore`, `FILSYS_NSLICE` | `filsys_ops.h`, `unixpc.h` | disklabel, mkfs, fsck, findfs |
| make | `filsys_mkfs`, `filsys_mkfs_opts_t`, `FILSYS_FLAVOR_*`, `filsys_word_codec_by_name`, `P7_NBLOCKS`, `V7_BSIZE` | `filsys_ops.h`, `pdp7fs.h`, `v7fs.h` | mkfs |
| check and repair | `FILSYS_CK_*`, `filsys_check_common`, `filsys_check_t`, `filsys_clri`, `filsys_ncheck`, `filsys_resolve_dups`, `filsys_add_badblocks`, `ffs_system_by_name`, `filsys_fl_alloc`, `filsys_apply_geom`, `filsys_resolve_byteorder` | `filsys_ops.h`, `check.h`, `v7fs.h` | fsck |

## Proposed shape

One rule for all of it: opaque handles, `int` and `const char *`, and nothing
the caller frees except by the handle's own close.

### Options

One object says which volume and how, for identifying, opening, making and
checking.  Its names are those of `mount.filsys -o`, so a new one is a new
string and not a new struct field.

```c
typedef struct filsys_opts filsys_opts_t;
filsys_opts_t *filsys_opts_new(void);
void filsys_opts_free(filsys_opts_t *o);
/* edition, offset, slice, label, arch, packing, codec, system, blocksize,
 * freemap, byteorder, force, nolock.  0; -EINVAL: no such name or value. */
int filsys_opts_set(filsys_opts_t *o, const char *name, const char *value);
```

### Identify

```c
typedef struct filsys_id filsys_id_t;
int filsys_id_open(filsys_id_t **out, const char *path, const filsys_opts_t *o,
                   const char **why);
void filsys_id_close(filsys_id_t *id);
int filsys_id_edition(const filsys_id_t *id);        /* FILSYS_* */
const char *filsys_id_editions(const filsys_id_t *id); /* "v7|sysiii" */
const char *filsys_id_system(const filsys_id_t *id); /* UFS, or NULL */
const char *filsys_id_note(const filsys_id_t *id);
int filsys_id_unsafe(const filsys_id_t *id, int writing);
int filsys_id_mount(filsys_t **out, const filsys_id_t *id, int readonly,
                    uid_t uid, gid_t gid, const char **why);
```

### Disk labels

```c
typedef struct filsys_disk filsys_disk_t;
int filsys_disk_read(filsys_disk_t **out, const char *path, const char *label,
                     const char **why);
int filsys_disk_new(filsys_disk_t **out, const char *kind, const char **why);
int filsys_disk_write(filsys_disk_t *d, const char *path, const char **why);
void filsys_disk_close(filsys_disk_t *d);
const char *filsys_disk_kind(const filsys_disk_t *d);
/* name: cyls, heads, sects, active, iv */
int filsys_disk_set(filsys_disk_t *d, const char *name, const char *value);
/* Slice n: 1 and *start, *sectors, *type; 0: not there. */
int filsys_disk_slice(const filsys_disk_t *d, int n, uint64_t *start,
                      uint64_t *sectors, int *type);
int filsys_disk_set_slice(filsys_disk_t *d, int n, uint64_t start,
                          uint64_t sectors, int type);
```

### Make

```c
/* blocks 0: as many as the slice or the file holds. */
int filsys_make(const char *path, uint64_t blocks, const filsys_opts_t *o,
                uint64_t *written, const char **why);
int filsys_opts_add_bad(filsys_opts_t *o, uint64_t block);
int filsys_opts_set_boot(filsys_opts_t *o, const void *boot, size_t n);
```

### Check and repair

```c
enum { FILSYS_CK_SALVAGE = 1, FILSYS_CK_PREEN = 2, FILSYS_CK_FORCE = 4,
       FILSYS_CK_YES = 8, FILSYS_CK_ASK = 16, FILSYS_CK_QUIET = 32 };
int filsys_fsck(filsys_t *fs, int mode);
/* after filsys_fsck: "errors", "missing", "dup", "used", "free", "inodes" */
int filsys_fsck_count(const filsys_t *fs, const char *name, uint64_t *n);
int filsys_clri(filsys_t *fs, uint32_t ino);
int filsys_ncheck(filsys_t *fs, uint32_t ino);
int filsys_resolve_dups(filsys_t *fs);
int filsys_add_badblocks(filsys_t *fs, const uint64_t *bad, uint32_t n,
                         int scan, int dry);
```

## Headers

`filsys.h` becomes the only installed header.  The types it needs move into
it; `filsys_engine.h` and `filsys_sys.h` stay in the tree, for the engine and
the kernel drivers, and are no longer installed.

## What stays as it is

`filsys_open`, `filsys_open_arch`, the file, directory and inode calls,
`filsys_set_report` and `filsys_choose_codec`.
