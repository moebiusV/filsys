# 5. Proposed architecture: `sys/unixfs/`

Mirror `sys/gefs/` but with a per-mount instance (no global) and no background
threads.

## 5.1 File layout

`sys/unixfs/` holds two things side by side: the frontend, from `src/openbsd/`,
and the engine, from `src/engine/`, as a subdirectory.

```
sys/unixfs/
  unixfs_vfsops.c     # struct vfsops: mount/unmount/root/statfs/sync/vget  (~mirrors gefs load.c)
  unixfs_vnops.c      # struct vops: lookup/create/.../reclaim            (~mirrors gefs vnops.c)
  unixfs_vnode.h      # struct unixfs_node { filsys_inode_t ino; ... }  (v_data payload)
  unixfs_kern.h       # the shim: alloc/log/time + filsys_io_kern declaration
  filsys_io_kern.c    # filsys_io_t over bread/VOP_STRATEGY              (from src/openbsd/)
  engine/             # the vendored engine, from src/engine/, via sys/conf/files
```

The `unixfs_*` files are the frontend (`src/openbsd/`); the `engine/` directory
is the vendored core (`src/engine/`). `filsys_io_kern.c` is the one
frontend-specific leaf and lives in the frontend, but `filsys_io_file.c` (pread)
and the log sink's stdout arm stay in `src/engine/`, because the installed
`libfilsys.a` must be self-contained (§0). Which leaf each build compiles is a
property of what its `SRCS` names, not of where the source sits.

The engine sources have to be *vendored* into the kernel tree. `sys/conf/files`
paths are `sys/`-relative and cannot name anything outside `src/sys`, and
OpenBSD has no loadable kernel modules (LKM was removed in 5.7), so there is no
"reference the libfilsys checkout" option. The userspace tools compile the same
engine files out of `sys/unixfs/engine/` through `.PATH` (§0), exactly as
`sbin/fsck_ffs` compiles `sys/ufs/ffs`; there is no `lib/libfilsys/` and no
`/usr/lib` story. The real choice, made before §0's file layout, since
it decides whether the engine builds under a second, more restrictive build
system, is a vendored manifest under `sys/unixfs/engine/` with a pin and a sync
script, or a patch against `-current` that people apply and rebuild. The sync
script is **not optional**: `MANIFEST.kernel` (§0) drops into five kernel trees
(OpenBSD, NetBSD, FreeBSD, Linux, Haiku, §1.4), so there are five drops to keep
in step, and "copy the files by hand" stops being a thing anyone can be trusted
to do.

## 5.2 Per-mount state

Replace GEFS's global `Gefs *fs` with a `struct unixfs_mount` embedded in
`mp->mnt_data`, holding one `filsys_edition_t` (already self-contained), the
device vnode, the resolved edition/geometry, and a single per-mount `rwlock`.
Each `unixfs_node` (in `vp->v_data`) holds the inode number + a cached decoded
`filsys_inode_t`.

## 5.3 I/O transport (`filsys_io_kern.c`)

`filsys_io_t.read(fs, buf, n, off)` → the kernel driver:

- clamps to `[fs->base, fs->base+imgsize)` (the `imgsize` the mount learned
  from `DIOCGDINFO`, or an `-o size=` override),
- for each `DEV_BSIZE`-aligned span, `bread(devvp, off/DEV_BSIZE, DEV_BSIZE, …)`
  and copy the partial head/tail,
- `write` mirrors with `getblk` + `VOP_STRATEGY` + `biowait`, honoring the
  `MNT_RDONLY` / `filsys_edition_t.readonly` flag.

Because libfilsys's block sizes (128/256/512/1024/4096/8192) need not equal
`DEV_BSIZE` (512), the transport does the sub-block assembly; the codec's
"logical block" abstraction is preserved unchanged.

This byte-offset path covers `VOP_READ`/`VOP_WRITE` through the buf path. It
does **not** cover `vop_bmap`/`vop_strategy`, which Phase 1 lists and which want
logical-block→physical-block, not a byte range. That comes from the new
`filsys_bmap_ino` primitive (§0, refactoring 7), not from `filsys_read_bytes`.

## 5.4 Allocation seam

```
void *filsys_alloc(filsys_alloc_kind_t kind, size_t n, int zero);
void  filsys_free(filsys_alloc_kind_t kind, void *p, size_t n);
```
Build-selected (§0): `configure` picks `filsys_alloc_user.c` or
`filsys_alloc_kern.c`. The kernel arm routes `FILSYS_AL_BLOCK` and
`FILSYS_AL_MOUNT` to a `pool(9)` each and the rest to `km_alloc(M_FILSYS)` with
`kd_nowait`; the userspace arm is `malloc`/`calloc` and `free` with `kind`
ignored. Eighteen allocation sites, `fs` in scope at fifteen.

## 5.5 Locking and concurrency

The kernel is preemptive/SMP; the engine is single-threaded and reentrancy-free
today (the FUSE adapter serializes via FUSE's own single-threaded loop). The
driver must therefore serialize engine entry:

- **Phase 1 (read-only):** a single per-mount `rwlock` held across
  read/lookup/getattr/readdir.  Held *exclusively* (as built, 2026-12-04):
  the engine's reads are not reentrant either, since they fill per-mount
  caches.  Data is copied out under the lock and `uiomove`d after it, so a
  page fault on a file of the same mount cannot find the lock held.
- **Phase 2 (read-write):** the same per-mount `rwlock` held exclusively across
  every mutation, *à la* GEFS's `fs->mutlk`, plus per-node `rwlock`s only where
  profiling shows. Do not copy GEFS's *global* lock; make it per-mount so
  two filsys mounts are independent.

The per-mount `rwlock` serialises *engine entry* (reentrancy). It does **not**
stand in for the VFS's per-vnode lock protocol, `vop_lock`/`vop_unlock`/
`vop_islocked`, which holds the parent vnode stable across a compound
`namei` → `VOP_LOOKUP` → `VOP_CREATE`. Those three ops need real bodies: an
`rrwlock` in `struct unixfs_node` and three one-line implementations, *à la*
`cd9660_lock`/`msdosfs_lock`. GEFS's nullop for them is one of the shortcuts
§2.5 warns against.

This per-vnode lock protocol is **BSD-family**, not a general "kernel" claim:
Linux's VFS holds `i_rwsem` on the parent across create/unlink itself, so a
Linux driver implements no lock ops and this subsection does not transfer there
(§1.4).

This is a deliberate, documented simplification: filsys's target images are
small, historical, and usually mounted for copy-in/copy-out, not as a hot
production root. A big per-mount lock is the correct first cut; it can be
refined later without changing the on-disk behavior.

## 5.6 Stat / time / statfs mapping

- `VOP_GETATTR`: `vattr_null` + fill from `filsys_read_inode` into
  `va_mode/va_nlink/va_uid/va_gid/va_size/va_atime/va_mtime/va_ctime/va_blocks`.
  (A tiny helper `unixfs_fill_vattr(fs, ip, struct vattr *)` lives in the
  kernel glue; it mirrors the userspace `filsys_fill_stat`.)
- `VOP_SETATTR`: map `va_size/va_mode/va_uid/va_gid/va_atime/va_mtime` onto
  `filsys_truncate_ino`/`filsys_chmod`/`filsys_chown`/`filsys_utimens`, but
  note the public chmod/chown/utimens are path-based; the inode-anchored
  exports from §4.3 cover this too.
- `VOP_STATFS` (`vfs_statfs`): fill `f_bsize/f_iosize/f_blocks/f_bfree/
  f_files/f_ffree` from the per-edition `statfs` op (`filsys_statfs`), then
  `copy_statfs_info(sbp, mp)` as GEFS/ffs do.
- Times: the engine already stores atime/mtime/ctime as epoch seconds
  (`filsys_inode_t`); convert with `nanotime(9)` on write.

## 5.7 Edition selection and geometry

`struct unixfs_args` (in `mount.h`) carries: `fspec`, `edition` (a `FILSYS_*`
selector), `readonly`, `offset`, `arch`, and the V8-family `geom`
(blocksize/freemap/byteorder). The `mount_unixfs(8)` tool parses
`-o edition=v7`, `-o offset=0`, `-o arch=vax`, `-o readonly`, etc., into this
struct. Two mount modes:

- **explicit**, `-o edition=v7` (default for determinism, matches the FUSE
  tool's `-v`);
- **autodetect**, `-o unix` (the `FILSYS_UNIX` pseudo-edition). The read-only
  probe already lives in the backends (`v7fs.c`/`v1fs.c`/`pdp7fs.c`, via each
  edition's `ops->probe`), so detection comes along free; only
  `filsys_detect.c`'s thin wrapper (fd, precedence order, class mapping) is
  userspace. With the transport build-selected (§0), `ops->probe` drops its
  `filsys_io_t *` argument and reads through `filsys_read_bytes` directly, a
  signature change to one vtable slot, but the conclusion holds: in-kernel
  detection is still feasible and still wants no fd. Prefer `mount_unixfs`
  probing in userspace and passing the resolved edition in `unixfs_args`, it
  keeps the kernel driver small, but in-kernel detection is equally feasible.
  The choice is size, not feasibility.

There is no third option: OpenBSD has no kernel-to-userspace helper (nothing
like Linux's `call_usermodehelper`), so the driver cannot spawn `mount_unixfs`
or any userspace process on its own behalf. Whatever runs in userspace,
detection in `mount_unixfs`, `fsck`, `mkfs`, does so before `mount(2)` or
offline, driven by the admin, never called by the kernel.

## 5.8 The vnode payload and inode life cycle

- `VOP_LOOKUP`: `filsys_lookup`-equivalent on the parent inode (via the
  inode-anchored `dir_lookup`), then `getnewvnode(VT_UNIXFS, mp,
  &unixfs_vops, vpp)` and cache the decoded inode in `vp->v_data`.
- `VOP_RECLAIM`/`VOP_INACTIVE`: free the node's cached state; mirror GEFS's
  `gefs_clunkdent`/`gefs_reclaim`.
- Hard-remove semantics (unlink of an open file): after §0 moves the
  open-handle table to the FUSE frontend, the vnode *is* the pin, `VOP_REMOVE`
  must not free while `v_usecount > 0`, and `VOP_INACTIVE` does the `ifree` at
  nlink 0.
- Device nodes: a `unixfs_devops` mirroring `spec_vops` (copy GEFS's
  `gefs_devops` pattern) for V6/V7 char/block specials; FIFOs via
  `unixfs_fifoops` only if `option FIFO` is on (Coherent pipes).
- Directory hard-links: OpenBSD forbids them at the syscall layer (`dolinkat`
  returns `EPERM` for `VDIR`, unconditionally, before `VOP_LINK`), so `vop_link`
  need not police directories. V7 images are built *out* of the construct (`..`
  is a genuine hard link, so every directory carries `nlink ≥ 2`), so the driver
  owns `.`/`..` in `VOP_MKDIR`/`VOP_RMDIR`/`VOP_RENAME`; the engine already does
  this (`filsys_mkdir` adds `..`, `filsys_rename` rewrites it, `do_link` guards
  the cycle).

## 5.9 The registration edits (the five diffs, unixfs edition)

1. `sys/conf/files`, `file unixfs/unixfs_vfsops.c unixfs`, `file
   unixfs/unixfs_vnops.c unixfs`, `file unixfs/filsys_io_kern.c unixfs`, plus
   the vendored engine sources under `unixfs/engine/`, each tagged `unixfs`.
2. `sys/conf/GENERIC`, `option UNIXFS`.
3. `sys/kern/vfs_init.c`, `{ &unixfs_vfsops, MOUNT_UNIXFS, 20, 0, MNT_LOCAL,
   sizeof(struct unixfs_args) }`.
4. `sys/sys/mount.h`, `struct unixfs_args`, `union mount_info` slot,
   `#define MOUNT_UNIXFS "unixfs"`, `extern const struct vfsops unixfs_vfsops;`.
5. `sys/sys/vnode.h`, `VT_UNIXFS` + `VTAG_NAMES`.

Plus the four userspace tools from `src/utils/` (§0 Repository layout), all in
`sbin/`: `mount_unixfs/`, `newfs_unixfs/`, `fsck_unixfs/`, `findfs_unixfs/`.

## 5.10 Superblock and the buffer cache

The engine holds a decoded copy of block 1 (`isize`, `fsize`, `fl.free[]`,
`fl.inode[]`, `time`, `fmod`) in `filsys_edition_t`, flushed once in
`v7fs_close`. In the kernel, `bread` also caches block 1, and the plan must say
who wins. The driver has to push the engine's in-core superblock into the buffer
cache *before* `vfs_sync` or unmount flushes the buffer cache to the device, or
sync writes a stale block 1 over a newer one. The engine already has this
ordering, `fl_dirty` flushes the superblock before an inode that references a
newly allocated block, "else a crash leaves the block both free and referenced"
, and the kernel sync path must honour the same contract; `MNT_FORCE` needs a
defined answer too.
