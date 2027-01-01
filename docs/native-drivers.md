# Native kernel drivers (`unixfs`)

`libfilsys` splits its format engine (`MANIFEST.kernel`, 28 libc-free C files)
from userspace convenience layers so the same on-disk codecs compile unmodified
into kernel modules and userspace servers.

## Contract and seams

A host driver supplies only three seams (`filsys_ops.h`, `filsys_sys.h`):

1. **`filsys_io_t` / `filsys_host_*`** — block read/write at a byte offset
   (for example `bread`/`VOP_STRATEGY` on BSD, bio/page cache on Linux).
2. **`filsys_alloc`** — kernel memory allocation with explicit tag/purpose.
3. **`filsys_now`** — current wall-clock time.

Rules enforced by `tools/check-kernel-engine.sh`:

- Zero libc dependencies inside `MANIFEST.kernel`.
- Every stack frame `<= 512` bytes.
- All edition and label detection lives in `filsys_detect.c` and `label.c`;
  drivers do not duplicate detection logic.

## Shipped drivers

- **OpenBSD (`src/openbsd/`)** — `sys/unixfs/` (read, write, remount, `exec`),
  plus `mount_unixfs`, `fsck_unixfs`, `newfs_unixfs`, and `disklabel_unixfs`
  installed via `tools/openbsd-drop.sh`.
- **Linux (`src/linux/`)** — out-of-tree `unixfs.ko` (read, write, remount,
  `exec`) built via `tools/linux-drop.sh`. Maintained out-of-tree rather than
  pursuing mainline upstreaming.

Both are verified locally in KVM guests (running each driver's `test.sh`
against `git archive HEAD`) before release; GitHub Actions also compiles the
Linux module.

## Planned 5.0 ports

- **NetBSD** — descriptor-table VFS (`vnodeopv_entry_desc`); rump kernels make
  iteration cheap.
- **FreeBSD** — flat `struct vop_vector` (`VFS_SET`), closest structurally to
  OpenBSD.
- **Haiku** — native `unixfs` alongside FUSE.
- **Plan 9** and **QNX** — message-family userspace servers (9P / resource
  manager).
- **macOS** stays on FUSE (no FSKit port).
