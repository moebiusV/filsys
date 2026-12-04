# filsys compared with retro-fuse and FUSE-sysv

This document compares filsys with two other programs that read and write
old UNIX filesystems:

- [retro-fuse](https://github.com/jaylogue/retro-fuse), by Jay Logue.  It
  runs the original V6, V7, 2.9BSD and 2.11BSD kernel code in user space.
- [FUSE-sysv](https://codefloe.com/mk2s/FUSE-sysv.git).  It is a new program,
  written in Zig, for the System V filesystem of the AT&T UNIX PC (3B1).

It replaces the earlier `docs/retro-fuse-comparison.md`.  That document
tested only V7 and left most of its tests for a "Wave 2".  This one runs every
test on all four retro-fuse editions, and adds FUSE-sysv.

Each verdict below comes from a run.  The command and the output it rests on
are given with it.  Where something could not be run, the document says so
and says why.  A defect is claimed only where there is an input that
reproduces it.

## Contents

1. What was run, and how
2. retro-fuse
3. FUSE-sysv
4. What filsys learned
5. What could not be done
6. The drivers

## 1. What was run, and how

| program | version | how it was driven |
|---|---|---|
| filsys | `unixpc` branch at e93928e, built clean from `git archive` | the library (`filsys.h`) and the FUSE mount (`mount.filsys`) |
| retro-fuse | fcbc8e9 | its four C APIs (`src/<ed>fs.c`), with a fault hook added to a scratch copy of `src/dskio.c` |
| FUSE-sysv | c2046ef, Zig 0.17.0, libfuse3 3.18 | its FUSE mount, and `sysv_unpack` |

The first runs used a build of the filsys working tree, which had changes that
were not committed.  The tests were run again on a clean build of e93928e.
Every result that was run on both builds came out the same, line for line:
Wave 1, write faults, read faults, crash prefixes, the semantics table, both
property runs and the real-disk reads.  The reproducers in section 4 were run
on the clean build.  The V6 and V7 crash runs on the clean build were
stopped part way (358 of 1394 and 1305 of 1400 filsys prefixes).  Every prefix
they did run matched the earlier run.

Every image was a copy.  Nothing in the filsys, retro-fuse or FUSE-sysv
repositories was changed, and the original disk images were never written.
Every mount was unmounted.

**One way of measuring for both programs.**  Both programs run the same
scripts, and `fsck.filsys -n` checks both results.  Its summary line is
`used blocks= free blocks= missing= dup= inodes= errors=`.  In the tables:

- **dup** counts blocks that are both in a file and on the free list, or in
  two files.  This is the dangerous kind of damage.  A later write can give a
  block that is in use to a second file.
- **struct** counts the structural errors: entries that point at free inodes,
  wrong link counts, bad block numbers.  The superblock summary counts are left
  out, and so are leaks.
- **leak** means `missing > 0`: blocks that are neither free nor in use.  It
  loses space and nothing else.

**The fault hook.**  `tests/comparison/retrofuse/dskio-fault-hook.patch` adds
`dsk_fault_arm(mode, n)` to retro-fuse's single I/O seam, `dsk_read` and
`dsk_write`.  `fsdrv` adds the same hook to filsys through `filsys_set_io`.
The modes are:

- 1: fail the n-th write with EIO.
- 2: fail the n-th read with EIO.
- 3: let n writes land, then `_exit(77)` on the next one.  This leaves a
  "crash prefix" on disk.

**retro-fuse's FUSE front ends were not built.**  They need the FUSE 2 headers,
which this machine does not have.  So retro-fuse was driven only through its
C API.  Wherever a finding matters for FUSE, the document says whether the
Linux kernel would let the call through.  This was checked on a filsys mount
with `mount.filsys -f -d`:

- `rename("d", "d/s/t")` gives EINVAL in the kernel, and FUSE is never asked.
- `truncate` of a directory gives EISDIR.
- `rmdir("d/.")` gives EINVAL.
- `link("f", "f")` gives EEXIST.

## 2. retro-fuse

retro-fuse runs the genuine kernel code.  So it reproduces the original
kernels' semantics exactly, including their limits.  This section keeps
three kinds of result apart:

- **faithful**: what the original kernel did.  It is not a defect of
  retro-fuse.
- **original bug**: a bug in the original kernel code, which retro-fuse
  carries with it.
- **adapter bug**: a bug in retro-fuse's own glue code
  (`src/<ed>fs.c`, `src/<ed>adapt.c`).

### 2.1 Wave 1, all four editions

```
python3 -I rfcmp.py BIN FILSYS OUT wave1 ED
```

| test | V6 | V7 | 2.9BSD | 2.11BSD | filsys (all four) |
|---|---|---|---|---|---|
| writes at each block-map boundary | pass | pass | pass | pass | pass |
| allocator integrity (1 MiB write, unlink, fsck) | pass | pass | pass | pass | pass |
| truncate to a size other than 0 | EINVAL (faithful) | EINVAL (faithful) | EINVAL (faithful) | pass | pass |
| `open(O_CREAT)` | SIGSEGV (adapter bug) | SIGSEGV (adapter bug) | SIGSEGV (adapter bug) | ENOENT (adapter bug) | pass |

These were the boundaries tested, with the sizes on each side of them:

| edition | boundaries |
|---|---|
| V6 | 4096 (small to large file), 917504 (7 x 256 blocks) |
| V7 | 5120 (10 direct blocks), 70656 (single-indirect ceiling) |
| 2.9BSD and 2.11BSD | 4096 (4 direct 1K blocks), 266240 (single-indirect ceiling) |

Every size read back correctly in both programs.

**A correction to the old document.**  It called 136192 bytes "the
single-indirect ceiling" for V7.  The V7 ceiling is 70656 bytes:
10 x 512 + 128 x 512.  136192 is a double-indirect size.  Both programs pass
the real boundary.

**O_CREAT.**  `v6fs_open`, `v7fs_open` and `bsd29fs_open` call `namei` with
flag 0 and then `maknode`.  `maknode` uses `u.u_pdir`, which only `namei`
with flag 1 sets, so the call crashes.  `bsd211fs_open` passes only
`O_ACCMODE` to the kernel, so `O_CREAT`, `O_TRUNC` and `O_EXCL` are dropped:
a create gives ENOENT, and an open-for-truncate does not truncate.

None of this can be reached through FUSE.  retro-fuse's FUSE 2 front end has
no `create` operation.  So the kernel calls `mknod` and then `open`, and
leaves `O_CREAT` out of the open.  The bug is still present at fcbc8e9.  It
hits any program that uses the C API.

### 2.2 Write faults

The test fails each of the W writes of one scenario in turn, then remounts
and checks.  The scenario: write 200000 bytes, mkdir, create, write, rename.

```
python3 -I rfcmp.py BIN FILSYS OUT wave1 ED      (fault-rf / fault-fs lines)
```

| | W | error reported to the caller | success reported, data lost | dup > 0 afterwards |
|---|---|---|---|---|
| retro-fuse V6 | 421 | 10 | 411 | 1 (n=418) |
| retro-fuse V7 | 416 | 1 | 414 | 1 (n=399) |
| retro-fuse 2.9BSD | 220 | 13 | 207 | 1 (n=213) |
| retro-fuse 2.11BSD | 222 | 16 | 205 | 1 (n=222) |
| filsys V6 | 1328 | 1325 | 0 | 0 |
| filsys V7 | 1330 | 1327 | 0 | 0 |
| filsys 2.9BSD | 730 | 727 | 0 | 0 |
| filsys 2.11BSD | 730 | 727 | 0 | 0 |

The original kernels' `bwrite` returns nothing, and `writei` never looks at
`B_ERROR`.  So a failed write is dropped and the caller is told it worked.
This is faithful to the originals.

On V7 the only fault that is reported is a failure of the superblock write in
the final sync.  The old document said that all 396 faults on V7 were
"swallowed", which made the fault test "vacuous".  That was nearly right, but
it missed the damage.  The final superblock write (block 1, n=399) fails, and
the image is left with `dup=28 missing=7268`.  The last fault on each of the
other editions does the same.

`shutdown` returns EIO in those cases, but retro-fuse's FUSE `destroy` handler
ignores what `shutdown` returns.  So through FUSE the damage would not be
reported at all.

filsys reports every fault except three.  In those three cases the data
still read back correctly after a remount.  It never leaves a dup.  The usual cost of a fault is a
one-block leak (`missing=1`), found by fsck and fixed by `fsck.filsys -s`.

**A second finding from the same run.**  retro-fuse's V7 `mkfs` leaves
`s_tfree = 0` and `s_tinode = 0`.  V7's own `mkfs.c` sets both.  The V7 kernel
never updates them, so they stay 0 for the life of the image.  See F2 in
section 4.

### 2.3 Crash prefixes

The test learns the W writes of a 17-step scenario from a clean run:

```
mkdir, create, a 200000-byte write, create, write, link, rename,
unlink, mkdir, create, rename a directory, rename over a file,
rmdir (refused), unlink, rmdir, truncate, unlink
```

Then, for each k from 0 to W, it runs the scenario again in a new process
that stops dead after k writes.  It runs `fsck.filsys -n` on what is left.

```
python3 -I rfcmp.py BIN FILSYS OUT crash ED
```

| edition | retro-fuse: prefixes with dup > 0 | filsys: prefixes with dup > 0 |
|---|---|---|
| V6 | 459 of 468 | 1041 of 1394 |
| V7 | 425 of 429 | 1053 of 1400 |
| 2.9BSD | 54 of 249 | 503 of 796 |
| 2.11BSD | 61 of 257 | 503 of 796 |

**What the dups are.**  Every dup in filsys is of one kind:
`block N dup; free-list`.  The block is in a file and also on the free list
in the superblock.  This happens because the superblock, which carries the
free-list cache, is written later than the inode and the indirect blocks
that already use the block.

retro-fuse has the same kind of dup, plus other damage:

- `free-list block N has bad count`;
- `dir N references free inode M`;
- many link counts that are too low.  A link count lower than the number of
  entries is the unsafe direction, because deleting one name then frees an
  inode another name still uses.

Neither program is crash-safe in the sense of "no dup at any prefix".  The
original kernels were not either.  That is what `sync` before halt and
`fsck` after a crash were for.

This contradicts filsys's README.  It says `crash_prefix_test` proves
`dup == 0` at every prefix.  This run, on the same library, finds dups at
most prefixes.  See F1 in section 4 for a small reproducer, and for the one
case that turns the free-list dup into a real cross-link.

On the 2.9BSD and 2.11BSD 1K-block editions, retro-fuse leaves fewer dups than
filsys.  Why was not studied.

**One run that varied.**  On V6, 21 of retro-fuse's 468 prefixes gave a
different fsck message in a second run.  The number of prefixes with a dup
stayed at 459.  filsys gave the same output both times.

### 2.4 Read faults

The test fails each of the R reads made while two files are read back, then
checks the results and the image.

```
python3 -I rfcmp.py BIN FILSYS OUT rfault ED
```

| | R | faulted read gave an error | read back right anyway | wrong data, no error | wrong error (ENOENT, EBADF) | image damaged |
|---|---|---|---|---|---|---|
| retro-fuse V6 | 415 | 7 | 403 | 1 | 4 | 3 |
| retro-fuse V7 | 415 | 17 | 398 | 0 | 0 | 1 |
| retro-fuse 2.9BSD | 209 | 12 | 197 | 0 | 0 | 0 |
| retro-fuse 2.11BSD | 209 | 6 | 197 | 2 | 4 | 0 |
| filsys V6 | 981 | 979 | 2 | 0 | 0 | 0 |
| filsys V7 | 1214 | 1212 | 2 | 0 | 0 | 0 |
| filsys 2.9BSD | 569 | 567 | 2 | 0 | 0 | 0 |
| filsys 2.11BSD | 569 | 567 | 2 | 0 | 0 | 0 |

Most of retro-fuse's "read back right anyway" cases are faults on read-ahead
blocks.  The buffer is thrown away and read again later.

**A read fault that writes to the disk.**  On V6 and V7, a read fault on an
inode block (block 8 on V6, block 14 on V7) leaves the image damaged:
`dir 1 references free inode 101`.  The cause is in the original `iget`.  On a
read error it calls `brelse` and then `iput` on the half-built in-core inode,
which is all zeros.  `iput` sees `nlink <= 0`, so it runs `itrunc` and
`ifree`, and frees a live inode on disk.  This is an original bug.  filsys
does not have it.  It is a candidate for `docs/original-bugs.md`.

Also on V6:

- n=20 gives wrong data with no error, and a garbage inode written back
  (`block 34550 bad; inode=97`).
- A fault on a directory read gives ENOENT instead of EIO.

On 2.11BSD, faults at n=9 (block 160) and n=17 (block 192) return wrong data
with no error.  Faults at n=1-4 return EBADF.

### 2.5 Semantics: rename, rmdir, mkdir, link, chmod

The test runs 33 short scripts through five programs:

- `rf-root`: retro-fuse as root;
- `rf-user`: retro-fuse as uid 100;
- `fslib`: the filsys library;
- `fuse`: the filsys FUSE mount;
- `host`: the host filesystem, as the POSIX reference.

```
python3 -I rfcmp.py BIN FILSYS OUT semantics ED
```

The filsys FUSE mount gave the host's answer in every case except these:

- `rename /` gives EXDEV, and `rmdir /` gives EBUSY, where the host gives
  EINVAL and ENOTEMPTY.  The kernel answers both without asking FUSE.
- Names of 15 and 31 characters give ENAMETOOLONG on V6, V7 and 2.9BSD.  The
  format holds 14.
- The link-count case shows stale counts (F5).

The filsys library differs from the host in the cases listed under F4.  The
kernel stops all of them before they reach FUSE.

What retro-fuse does differently:

| case | V6, V7, 2.9BSD | 2.11BSD | kind |
|---|---|---|---|
| rename a directory into its own subtree | **ENOENT, and the directory is cut off from the root** | EINVAL (right) | adapter bug |
| rename a directory over an empty one | right | **parent link count one too high** (`2 entries=4 link=5`) | original bug |
| rename a file over a directory, or the reverse | right | ENOTDIR and EISDIR swapped | adapter bug (errno mapping) |
| rename or rmdir onto a non-empty directory | ENOTEMPTY | **EREMOTE** | adapter bug (errno mapping) |
| `chmod` of the sticky bit by a user | — | **ELIBACC** (BSD EFTYPE, not mapped) | adapter bug (errno mapping) |
| rename of `.` or `..` | EBUSY | EINVAL, EEXIST | faithful |
| link to a directory | root: allowed; user: EPERM | the same | faithful |
| unlink a directory | root: allowed; user: EPERM | the same | faithful |
| mkdir under a regular file | root: ENOTDIR; user on V7: EACCES | ENOTDIR | faithful |
| name of 15 or more characters | cut to 14, so a second create gives EEXIST | allowed (2.11 has long names) | faithful |
| trailing slash on a file name | accepted (`rename /a/ /b` works) | ENOTDIR | faithful |

**The rename that cuts a directory off.**  Take
`mkdir /d; mkdir /d/s; rename /d /d/s/t` on V6, V7 or 2.9BSD.

1. The lookup of the destination leaves `u_error = ENOENT`.
2. `v7fs_isindir` then calls `namei`, which sees the stale error and returns
   NULL.  So the check that the destination is not inside the source passes.
3. `link` and `unlink` run, `reparentdir` fails, and ENOENT is returned.

`/d` is now a cycle, `d -> s -> t -> d`, with no path to it from the root.
This was shown with gdb.  The same function has a typo nearby:
`if (oldip == NULL && v7_u.u_error != ENOENT)` should test `newip`.  Through
FUSE the Linux VFS refuses this rename first.

**2.11BSD errno values.**  The 2.11BSD adapter passes BSD errno numbers to
Linux unchanged.  So ENOTEMPTY arrives as EREMOTE, ENAMETOOLONG as ENOSR,
ELOOP as ETIME and EFTYPE as ELIBACC.  This is reachable through FUSE.

**The 2.11BSD rename link count.**  The genuine 2.11 `rename` in
`ufs_syscalls.c` (near lines 1024-1030) removes the old directory but does not
decrement the parent's link count.  Reproducer:

```
mkdir /p; mkdir /p/a; mkdir /p/b; rename /p/b /p/a
fsck.filsys -v bsd211 -n IMG    ->   ... entries=3 link=4
```

filsys gets this right.  It is a candidate for `docs/original-bugs.md`.

### 2.6 Random operation sequences against a model

The test makes 40 seeds of 150 random operations each, run as uid 100 in a
small tree.  The operations are create, write, verify, truncate, unlink,
mkdir, rmdir, rename, link and chmod.  The host filesystem is the model.

```
python3 -I rfcmp.py BIN FILSYS OUT property ED
python3 -I propsum.py OUT ED        (first divergence per seed)
```

Run as generated, the sequences include operations that the host refuses.
retro-fuse then diverges early, for faithful reasons: reading a directory is
allowed, and a user gets EPERM for unlinking a directory.  The filsys library
diverges too, because of F4: it accepts write and truncate on directories, and
these corrupt them.

| | fsck not clean (of 40 seeds) |
|---|---|
| retro-fuse V6, V7, 2.9BSD | 24 |
| retro-fuse 2.11BSD | 1 (seed 36, the rename link count) |
| filsys library V6, V7, 2.9BSD | 40 |
| filsys library 2.11BSD | 33 |
| filsys FUSE, all editions | 0 |

Through FUSE the kernel refuses those operations first.  The filsys FUSE
mount gave the host's result for every operation in all 40 seeds, on every
edition.  Every image it left was clean.

**A fairer run.**  `propok` takes each seed and keeps only the operations
the host accepted.  Every program then runs the same, all-legal sequence.

```
python3 -I rfcmp.py BIN FILSYS OUT propok ED
```

| | seeds with a failed operation | fsck not clean |
|---|---|---|
| retro-fuse V6 | 1 (a user's rmdir of a mode-600 directory: EACCES, faithful to V6) | 0 |
| retro-fuse V7 | 0 | 0 |
| retro-fuse 2.9BSD | 0 | 0 |
| retro-fuse 2.11BSD | 10, all `chmod 1777` by a user: 2.11BSD refuses the sticky bit with EFTYPE, which arrives unmapped as ELIBACC | 1 (seed 36) |
| filsys library, all editions | 0 | 0 |
| filsys FUSE, all editions | 0 | 0 |

After this run the trees still differ from the host's in some seeds.  These
differences were sorted by cause:

- The host keeps a set-user-id bit after a write.  retro-fuse and filsys both
  clear it, as the original kernels did.
- The host's dump cannot list a directory that the script made mode 644.
- On the FUSE mount, nlink, size and mode are stale across hard links.  This
  is F5.

None of these is a fault in the program under test, apart from F5.

### 2.7 Reading real disks

`realread.sh` dumps each disk three ways and compares them: through retro-fuse,
through the filsys library and through a read-only filsys FUSE mount.  Each
dump records the name, type, mode, link count, size and content hash of every
file.

```
sh realread.sh BIN FILSYS WORK ED images/DISK [SKIP COUNT]
```

| disk | entries | retro-fuse vs filsys | filsys library vs FUSE |
|---|---|---|---|
| v6-rk0 | 341 | identical | identical |
| v6-rk1 | 628 | identical | identical |
| v7-rp06 (first 5000 blocks) | 211 | identical | identical |
| v7-rl02 | 1953 | identical | identical |
| 29bsd-rl02 | 247 | **retro-fuse hangs after 7 entries** | 1 file differs: `open:EACCES` for the mounting user |
| 211bsd-rp06, slice 0 | 13704 | **419 entries missing, 438 with the wrong content** | 15 files differ: `open:EACCES` (modes 4111, 6111 and similar) |

**The 2.9BSD hang (adapter or original bug, cause not isolated).**  Listing
any directory of 37 or more entries hangs.  At 36 entries (608 bytes) it lists
the directory; at 37 entries (624 bytes) it hangs.  V7 lists 40 with no
trouble.  The hang is in `bsd29_iget`, called from `bsd29fs_enumdir`, which
spins on an in-core inode marked `ILOCK`.  This was seen in gdb.  The FUSE
`readdir` reaches the same function.  The disk's own `/bin` hangs the same
way.

```
{ echo "mkdir /big 755"; for i in $(seq 1 37); do echo "create /big/f$i 644"; done; } > big.s
rfdrv-bsd29 mkfs b.img 4000 0; timeout 10 rfdrv-bsd29 run b.img big.s   ->  exit 124
```

**The 2.11BSD wrong lookups (adapter bug, root cause found).**  Some
examples:

- `/usr/doc/2.10/setup.2.11/1.t` returns the content of `0.t`.
- `/usr/src/new/l11` lists the files of `/usr/src/new/m11`.
- Most of `/usr/man/cat3` gives ENOENT or another file.

The cause is in `src/bsd211adapt.c`:

```c
int16_t bsd211_bcmp(bsd211_caddr_t b1, bsd211_caddr_t b2, int16_t length)
{
    return memcmp(b1, b2, (size_t)length);
}
```

`memcmp` returns an `int`, and glibc does not promise that it is -1, 0 or 1.
Comparing `"bbc"` with `"abc"`, the memcmp in this process returned
`0x800000`, seen in gdb.  Cut to 16 bits, that is 0.  So `namei` (in
`ufs_namei.c`, line 480) decides that `bbc` is `abc`.  Which pairs of names
match depends on the glibc build, the CPU and how the buffers are aligned.
That is also why a create sometimes failed with a false EEXIST in the earlier
runs.

The first notes on this run said this cast had been ruled out.  That test was
wrong: it compiled a small program in which the compiler worked out memcmp's
result itself.

The bug hits writes as well as reads:

```
mkdir /x 755; create /x/abc 644; write /x/abc 0 100 1; create /x/bbc 644; write /x/bbc 0 200 2
```

retro-fuse 2.11BSD reports success for all five steps.  But `/x/bbc` does not
exist, and `/x/abc` now holds the 200 bytes meant for `bbc`.  V6, V7 and
2.9BSD do not use this function, and they create both files.

To confirm the cause, `bsd211_bcmp` was changed in a scratch copy to return
`memcmp(...) != 0`.  With that change retro-fuse reads all 13704 entries of
the 2.11BSD disk exactly as filsys does: 0 lines differ.  The synthetic case
above then creates two separate files.

### 2.8 Summary of retro-fuse's defects

| defect | editions | kind | reachable through FUSE | reproducer |
|---|---|---|---|---|
| `open(O_CREAT)` crashes | V6, V7, 2.9BSD | adapter | no | `ocreat /new 644` |
| `open` drops O_CREAT, O_TRUNC, O_EXCL | 2.11BSD | adapter | yes (O_TRUNC) | `ocreat /new 644` gives ENOENT |
| `bcmp` cut to 16 bits: wrong file, lost create, false EEXIST | 2.11BSD | adapter | yes | 2.7 |
| a directory of 37 or more entries hangs the listing | 2.9BSD | not isolated | yes | 2.7 |
| BSD errno values not mapped | 2.11BSD | adapter | yes | 2.5 |
| rename into own subtree cuts the directory off | V6, V7, 2.9BSD | adapter (stale `u_error`) | no | 2.5 |
| write errors not reported; final superblock write failure leaves dups | all | original, plus `destroy` ignoring shutdown | yes | 2.2 |
| a read fault on an inode block frees a live inode | V6, V7 | original (`iget`) | yes | 2.4 |
| rename of a directory over an empty one leaves the parent's link count high | 2.11BSD | original | yes | 2.5 |
| `mkfs` leaves `s_tfree` and `s_tinode` at 0 | V7 | adapter | — | 2.2 |

Where retro-fuse is the better program:

- Its semantics are the originals', exactly, which is its purpose.  filsys
  copies them only where it chooses to.
- It shows the owners and groups on the disk, mapped through `-o mapuid` and
  `-o mapgid`.  filsys reports every file as the mounting user.
- On the 1K-block BSD editions it leaves fewer dups at crash prefixes (2.3).
- Its test suite checks results with the original `icheck` and `dcheck` under
  SIMH.  filsys's `test_oracle` does a similar job.

## 3. FUSE-sysv

The results in this section were produced by a separate run with its own
drivers (`tests/comparison/fusesysv/`).  They are reported here in the same form as
above.

FUSE-sysv mounts either a whole UNIX PC disk or a raw filesystem image.  A
whole disk is called a "volume": a volume home block, slices and a bad-block
table.  A raw image is one slice on its own, as `s4export` makes.  FUSE-sysv
also ships `sysv_unpack`, which copies a filesystem out to a host directory
without FUSE.  Its volume code is a port of `s4d.c` from the `s4-3b1-pc7300`
tools, not of the UNIX PC kernel.  Its own tests pass:
`zig build test` reports `Build Summary: 37/37 steps succeeded`.  It has no
checker of its own.

The UNIX PC 3.51 kernel source (`uts/kern/io/gd.c`, `sys/gdisk.h`) was at
hand.  It is quoted below wherever the two programs disagree about what the
real driver did.

### 3.1 Read fidelity on real disks

`readcmp.sh` mounts each disk read-only with both programs.  It walks both
trees with `treedump.py`, recording for each entry the name, type, mode, size,
link count, owner, device number, mtime, symlink target and the SHA-256 of
the content.  `fsdump.c` then dumps the tree a third time through the filsys
library.  That dump shows the owners on the disk and makes no permission
checks.

| disk | entries | names, types, modes, sizes, links, mtimes, content | device numbers | owners shown |
|---|---|---|---|---|
| vcf (1024/8/17) | 3149 | identical | FUSE-sysv: all 128 are 0,0 | filsys: the mounting user |
| robbins-allsw (1400/16/17) | 1409 | identical | FUSE-sysv: all 95 are 0,0 | filsys: the mounting user |
| robbins-full (1400/16/17) | 2758 | identical | FUSE-sysv: all 95 are 0,0 | filsys: the mounting user |
| robbins-empty | 2 | identical | none | — |
| 3.51 install floppies 01-04 (40/2/10) | 3, 3, 66, 3 | **FUSE-sysv lists an empty root** | — | — |

**Device numbers.**  `dev/console` holds the address bytes `00 01 00`, which
is major 1, minor 0.  filsys reports exactly that.  FUSE-sysv's `hlops.zig`
says the filesystem "stores no device numbers we surface", so it shows 0,0.
filsys is right.

**Inode numbers.**  FUSE-sysv does not mount with `use_ino`, so the kernel
gives each path a number of its own, and two names for one file look like
two files:

```
filsys:    bin/cp 67   bin/ln 67   du -sk bin: 1202   find -samefile bin/cp: 2
FUSE-sysv: bin/cp 3    bin/ln 4    du -sk bin: 1288   find -samefile bin/cp: 1
```

**Floppies.**  FUSE-sysv always keeps the last sector of each track as a
spare (`lstrk = pstrk - 1` in `vhb.zig`).  The 3.51 driver uses
`psectrk & -2` sectors per track.  That is 10 on the floppy, which has no
spare, and 16 on the 17-sector hard disk.  So on the floppy, 30 of the 73
tracks of slice 1 hold data in the sector that FUSE-sysv skips.  filsys keeps
a spare only when a track has an odd number of sectors, as the driver does.
filsys is right.

**Owners and permissions.**  FUSE-sysv shows the real owners and makes no
permission checks.  filsys shows every file as owned by the mounting user, and
mounts with `default_permissions`.  So on vcf, 12 files cannot be read by a
user who is not root (`etc/fixes` is mode 0000, `usr/bin/uucp` is mode 4111).

### 3.2 Volume handling

`labeltests.sh` builds a 60/4/17 volume.  `vhbpatch.py` makes one variant of
it per case.  For a bad sector, it moves the sector's content to its spare and
overwrites the sector with `BAD!`.  A program that remaps the sector reads the
original; one that does not reads `BAD!`.

| case | 3.51 driver (`gd.c`) | filsys | FUSE-sysv |
|---|---|---|---|
| no table; empty table; one bad sector | reads | ok | ok |
| bad sector on cylinder 0 | remaps | ok | **wrong**: counting stops at cylinder 0 |
| needed entry in cell 65 | remaps | ok | **wrong**: reads only 64 cells |
| full first table block, entry in block 2 | follows the link | ok | **wrong**: no chain |
| 127 entries, a 128th in block 2 | "Bad block table overflow"; never reads block 2 | **wrong**: remaps the 128th | wrong |
| `nxtind` cycle | ignores `nxtind` | ok | ok |
| a block that links to itself (OB-3) | hangs | refuses | reads it once |
| two bad sectors on one spare (OB-4) | accepts; the data is lost | refuses | **wrong data, no error** |
| replacement itself bad (OB-5) | uses it | refuses | ok |
| table checksum wrong | opens with no remapping | refuses | remaps from the bad table |
| home-block checksum wrong, or summed over 512 bytes only | refuses | refuses | mounts |
| old-style partition table | reads the 32-bit start | reads it | refuses: `BadPartition` |
| filesystem in slice 1, no slice 2 | — | finds it | needs `--partition 1` |
| slot 2 empty, filesystem in slice 3 | opens | ok | refuses: `BadPartition` |

**Writing a volume.**  FUSE-sysv's README says volumes are read-only, but its
latest commit made them writable.  A test on a copy of the vcf disk wrote a
1 MiB file, made a directory, copied a file and removed `UNIX3.51`.  fsck
then found the volume clean (`errors=0`), and the same test was clean with
filsys.

On a floppy, FUSE-sysv writes with the same wrong sector layout it reads
with.  After `mkdir newdir; echo hello > newfile` on a copy of floppy 03,
fsck reports `errors=3`.  The new entries went to a sector that neither the
driver nor filsys will read.

### 3.3 Writes on a raw filesystem image

`slicecopy.c` copied slice 2 of the vcf disk out through filsys's label code.
`writecmp.sh` ran the same operations through each FUSE mount.  It then
checked each result with `fsck.filsys -n`, by mounting it read-only in both
programs, and with `sysv_unpack`.

The two programs agree on all of these:

- writes of 1 byte to 3 MiB across every boundary;
- overwrite, append, a write past the end (a hole);
- truncation down, up and to zero;
- plain renames, moving a directory, link and unlink;
- rmdir of a non-empty directory (both refuse it).

They differ here:

| operation | filsys | FUSE-sysv |
|---|---|---|
| rename a file over another file | ok | the replaced inode is leaked |
| rename a directory over an empty one | ok | link counts wrong, the old directory leaked |
| rename a directory over a non-empty one | ENOTEMPTY | **allowed**; its contents are orphaned |
| more than 100 creates, then as many unlinks | **`s_tinode` 100 too low** | ok |
| `mkfifo` | **EEXIST** for a name that does not exist | ok |
| a 15-character name | ENAMETOOLONG | cut to 14, as the original kernels did |
| new entry in a directory with a free slot | uses the slot | adds a block: a 32-byte root became 2048 bytes |
| symbolic link | ENOSYS | creates mode 0120777, which 3.51 cannot read |

The whole vcf run ended like this:

```
filsys:    free inode count wrong in superblock: 12171 free but s_tinode=12093
           used blocks=35183 free blocks=24343 missing=0 dup=0 ... errors=1
FUSE-sysv: 2084 entries=0 link=1 (unreferenced); 2508 entries=1 link=2; 2509 entries=2 link=3
           used blocks=35187 free blocks=24339 missing=0 dup=0 ... errors=3
```

Neither program ever gave a block to two owners (`dup=0`) or lost one
(`missing=0`).

**A trap in testing FUSE daemons.**  `fusermount -u` returns before the daemon
has written its last blocks.  If fsck runs before then, it reads a
half-written image.  An image copied over the file in that gap can even take
the old daemon's last superblock write.  The FUSE-sysv harness waits for the
daemon to exit (`umwait.sh`).

The retro-fuse harness did not wait at first.  It was fixed to run
`mount.filsys -f` as a child and wait for it.  Every filsys FUSE result in
section 2 comes from runs made after the fix.  The results were the same as
before the fix, except for one false fsck error in an unfixed 2.11BSD
semantics run.

### 3.4 What FUSE-sysv does better

- It shows the real owners of files, and a user who is not root can copy a
  whole archive disk through it.
- `sysv_unpack` extracts a disk with no FUSE at all.
- It creates FIFOs, which System V has.
- It reads damaged volumes that filsys refuses outright.  That is useful for
  getting data off a disk, though for a shared spare it returns the wrong data
  without a word.
- It has Windows and macOS back ends.  They were not built or tested, and its
  README calls them unverified.

## 4. What filsys learned

**Status (filsys 5.0, unreleased):** F1 to F11 are fixed, each with a test in
`test_matrix` (or, for F5, in `test.sh` under a live mount), and both
candidates below are in `docs/original-bugs.md` as OB-17 and OB-18.  NEWS
lists the fixes.  With the fixes, `filsys-repro.sh` gives: R1 no prefix with a
block free and in use (leaks only); R2 counted totals; R3 both directories
reported unreachable; R4 and R5 the calls refused, the volume clean; R6 the
other name's size right at once; R7 every link count left high, none low.

Each defect below has a reproducer.  Unless a line says otherwise, every
reproducer was run on a clean build of e93928e.  R1 to R7 are in
`tests/comparison/retrofuse/filsys-repro.sh`:

```
sh filsys-repro.sh FILSYS BIN WORK [images/v7-rp06.disk]
```

### F1. A crash while appending through an indirect block leaves a block both free and in use

This happens on all four editions.  An append that needs a new data block
under an indirect block already on disk writes the indirect block (and the
inode) before the superblock.  The superblock's free-list cache still lists
the new block as free.  A crash in that window leaves `block N dup; free-list`.

```
R1: create /f; write 6000 bytes; then crash the append "write /f 6000 2500 1" after k writes
v6:     20 writes; prefixes with dup>0: 3-16
v7:     20 writes; prefixes with dup>0: 3-16
bsd29:  14 writes; prefixes with dup>0: 3-10
bsd211: 14 writes; prefixes with dup>0: 3-10
bsd211, prefix 6:
  block 3990 dup; free-list
  block 3989 dup; free-list
  used blocks=11  free blocks=3827  missing=0  dup=2  inodes=4/2560 used  errors=3
```

Mount the image again without running `fsck -s`, and write one more file.
The next allocation hands the block that is still in use to the new file:

```
  block 3990 dup; inode=103 (owner 102)
  block 3989 dup; inode=103 (owner 102)
```

`fsck.filsys -y` does not repair the free-list dup.  Only `-s` (rebuild the
free list) does.

Three things need changing:

- The README says `crash_prefix_test` proves `dup == 0` at every prefix.
- The comment on `fl_dirty` in `alloc_freelist.c` says the same.
- The superblock flush now protects only `write_inode`, not the indirect-block
  path.

Either the superblock must reach the disk before any block that points at a
newly allocated block, or the claim must change to "fsck -s recovers".  The
crash test in 2.3 finds the same kind of dup at most prefixes of the bigger
scenario.

### F2. statfs trusts V7's `s_tfree` and `s_tinode`

No V7 kernel keeps these two counts up to date.  filsys reports them as they
are.

```
R2: a V7 rp06 disk, first 5000 blocks, mounted read-only
fsck:   free block count wrong in superblock: 1298 free but s_tfree=4798
        free inode count wrong in superblock: 1387 free but s_tinode=1598
statfs: blocks=5000 bfree=4798 files=1600 ffree=1598
```

On an image made by retro-fuse's V7 `mkfs` (both counts 0), filsys keeps
adjusting the counts from 0.  After a 1 MiB write and an unlink, fsck finds
`7677 free but s_tfree=2065`.

filsys already recounts for 32V and System III (OB-9).  V7 needs the same:
count the free list at mount, or at statfs.

### F3. fsck misses a directory cycle cut off from the root, and duplicate names

```
R3: retro-fuse V7: mkdir /d; mkdir /d/s; rename /d /d/s/t   (= ENOENT)
fsck.filsys -v v7 -n -f:  ... missing=0 dup=0 inodes=4/2560 used errors=2
```

The two errors are the superblock counts from F2.  The tree is now empty from
the root, but three inodes are in use: `/d`, `/d/s` and `/d/s/t` form a
cycle.  fsck says nothing about it.  `-y -f` also calls the image clean.  The
link counts balance inside the cycle, so the per-inode count check passes.
fsck needs a reachability pass: every directory in use must be reachable from
the root.

```
R4: filsys library: create /a; create /b; link /a /b   (= 0)
dump:  /b f 644 1 ...  listed twice
fsck:  ... errors=0
```

Two entries in one directory have the same name.  fsck does not check for
this.

### F4. The library's path calls do not check their arguments

These are C API only.  The Linux kernel stops every one of them before FUSE
(section 1).  But a program that links the library gets a corrupted volume
and a return value of 0.

| call (R5, and R4 above) | returns | fsck afterwards |
|---|---|---|
| `link /a /b` with `/b` existing | 0 | a duplicate name (R4) |
| `rename /a /f/b` with `/f` a regular file | 0 | an entry written into the file; `102 entries=0 link=1 (unreferenced)` |
| `rmdir /d/.` | 0 | `dir 2 references free inode 102` |
| `rename /d/. /e` | 0 | a hard link to a directory; `2 entries=3 link=4` |
| `trunc /d 0` on a directory | 0 | its entries are gone; `101 entries=0 link=1 (unreferenced)` |
| `write /d 0 100 1` on a directory | 0 | garbage entries; `dir 102 references free inode 2350`, `errors=9` |
| `rename /nx /nx`, which does not exist | 0 | clean, but it should be ENOENT |

The cause is that `resolve_parent` in `filsys_path.c` and the `_in`
primitives do not check:

- that the parent is a directory;
- that the target name exists, or does not exist, as the call requires;
- that the last component is not `.` or `..`;
- that a write or truncate is not aimed at a directory.

The FUSE front end works only because the kernel checks all of these first.

### F5. Through FUSE, a hard link shows stale nlink and size for up to a second

```
R6:  touch a; ln a b; ln a c; rm b   ->  stat: a nlink=1, c nlink=3
     echo hello > x; ln x y; append 70000 bytes to x
       ->  stat y: size 6; cat y | wc -c: 6
     1.5 s later  ->  a nlink=2, c nlink=2, y size=70006
```

The kernel caches attributes per name for `attr_timeout`, which is 1 s.  When
the file changes through another name, filsys does not tell the kernel.  A
reader that trusts `st_size`, as `cat` does, reads only 6 bytes.

There are two fixes:

- send `fuse_lowlevel_notify_inval_inode` for the inode after every change;
- or set `attr_timeout=0` for inodes with `nlink > 1`.

retro-fuse uses the same high-level FUSE 2 interface, so it is probably the
same.  That was not run, because its FUSE build was not possible.

Fixed in filsys first by the first fix, for the names the adapter has seen
(fuse_invalidate_path from a thread of its own, in `fuseops.c`), and then, in
4.3.0, at the root on Linux and the FreeBSD family: `fuseops_ll.c` uses
libfuse 3's low-level API, where the kernel's node is the inode, so every
name of a file is one node and nothing is left stale.  NetBSD (librefuse),
OpenBSD (libfuse 2.6) and macOS keep the path adapters.

### F6. Link counts are written after the entries they count

```
R7 (V7, crash prefixes; "entries=E link=L" where L < E is unsafe):
link  (link /a /b), 5 writes:        k=2 [102 entries=2 link=1]
mkdir (mkdir /p/q), 14 writes:        k=9-11 [102 entries=3 link=2]
rename dir (rename /p/d /q/d), 14:    k=2 [100 entries=3 link=2]; k=7,8 [102 entries=3 link=2]
```

`link` writes the new entry before it raises `nlink`.  A crash between the two
writes leaves a file with two names and a count of 1.  An unlink of either
name would then free the inode while the other name still points at it.  The
README says the write path follows the soft-updates rule "never point to a
structure before initialising it".  For link counts it does not.  fsck repairs
the count, so this is within "fsck -s recovers", but the README overstates the
ordering.

### F7. fsck explains crash leaks as a dump/restor tape

Every leak from a crash or a fault, `missing > 0`, is followed by this
explanation:

```
missing=1: the free-block list is incomplete -- the dump(8)/restor(8) tape
signature (dump writes the i-list and data blocks but NOT the free list ...
```

It appears in 2.2, 2.3 and 2.5 for images that never saw a tape.  It should
name the possible causes (a crash or a write error, as well as a restored
tape), or appear only when the image looks like a restor.

### F8. `s_tinode` drifts 100 too low (found by the FUSE-sysv run)

After more than 100 creates followed by as many unlinks, `s_tinode` is 100
too low.  This shows on V7 and System V, but not on sysiii in that test.

```
tinode.py FILSYS WORK MNT c101,u1-101  ->  free inode count wrong in superblock: 5118 free but s_tinode=5018
tinode.py FILSYS WORK MNT c100,u1-100  ->  errors=0
```

It was confirmed on a clean build of e93928e and on `main` at 9ac32a0.
statfs reports the wrong count.  `fsck.filsys -p -f` and `-y -f` report the
error but do not repair it; only `-s` does.

### F9. System V FIFOs (found by the FUSE-sysv run)

On sysiii, sysvr2 and sysvr4:

- `mkfifo` fails with EEXIST on a name that does not exist
  (`micro.sh RAW WORK mkfifo`).
- A FIFO inode written by FUSE-sysv (mode 010644) is shown as a regular file.

The comment in `filsys_mknod_in`, "A FIFO has no on-disk type in any of these
editions", is wrong for System III and System V.

### F10. A 128th bad-block entry is honoured (found by the FUSE-sysv run)

The 3.51 driver holds 127 entries: `j` runs from 1 while `j < szbb`, and
`szbb` is 128.  At the 128th it reports "Bad block table overflow" and never
reads a second block.  filsys's `UNIXPC_BBT_MAX` is 128, and filsys reads the
second block.  Reproducer: `vhbpatch.py IMG chain128`.  The text of OB-13
("keeps at most HDMAXBADBLK, 128") needs the same correction.

### F11. The reason for a refused volume is hidden (found by the FUSE-sysv run)

With no slice named, a refused bad-block table is reported as
"unixpc disk label, but no filesystem in any slice".  The real reason, such as
"two bad blocks share one alternate", appears only with `-o slice=2`.

### Candidates for `docs/original-bugs.md`

filsys avoids both of these:

- **V6 and V7 `iget`: a read error frees the inode.**  On a failed read
  `iget` calls `iput` on a zeroed in-core inode, whose `nlink` is 0.  So
  `itrunc` and `ifree` free the live inode on disk (2.4).
- **2.11BSD `rename`: the parent's link count is left one too high** when a
  directory replaces an empty directory (2.5).

### Worth adopting

- **On-disk owners.**  An option to report the owners on the disk, as
  retro-fuse (`-o mapuid`) and FUSE-sysv do.  Or a read-only archive mode
  without `default_permissions`, so that a user who is not root can copy a
  whole disk.
- **An extract command** built on the library, like `sysv_unpack`.
  `tests/comparison/fusesysv/fsdump.c` shows that the library can already do it.
- **A read-only salvage mode** for volumes whose bad-block table filsys
  refuses.  It would read as the driver did, and warn on every file that
  touches a doubtful sector.
- **Checking the arguments in the library, not only in FUSE** (F4).
  A random sequence run through the library and through FUSE (2.6) is a
  cheap test that the two give the same answers.

## 5. What could not be done

- **retro-fuse's FUSE front ends.**  They need the FUSE 2 headers, which this
  machine does not have.  So every retro-fuse result comes from its C API.
  Where it matters, the text says whether the Linux kernel would let the call
  through.  F5's stale attributes were not checked on retro-fuse.
- **The 2.9BSD real disk through retro-fuse.**  The listing hangs on any
  directory of 37 or more entries (2.7).  The cause of the hang was not
  found.
- **The crash test used a new process per prefix**, ended with `_exit`, and
  not `fork`.  Each prefix runs the scenario from the start in a new process.
  The effect is the same: the k writes land and nothing after them does.
- **Part of the clean-build crash runs.**  The clean filsys build ran 358 of
  1394 V6 prefixes and 1305 of 1400 V7 prefixes before those runs were
  stopped.  All of them matched the full earlier run.  The 2.9BSD and 2.11BSD
  crash runs were complete on both builds.
- **FUSE-sysv.**
  - The Windows and macOS builds were not made.
  - No real disk with a non-empty bad-block table was at hand, so the
    volume results rest on crafted volumes read against the 3.51 driver
    source.
  - There is no real 3B1 disk with a FIFO, a symbolic link or an old-style
    partition table.
- **Exact original behaviour where none was run.**  The "faithful" verdicts in
  2.5 rest on retro-fuse running the original code, and on reading that code.
  None of them was checked against the original system running under SIMH.

## 6. The drivers

The drivers are in `tests/comparison/`.  They are not built by `make`: each
needs the other program's source tree, which the repository does not carry.  They take the
build directory and the filsys tree as arguments, and they write only to the
work directory they are given.

**retro-fuse (`tests/comparison/retrofuse/`)**

| file | what it does |
|---|---|
| `dskio-fault-hook.patch` | adds `dsk_fault_arm` and the read/write counters to retro-fuse's `src/dskio.c` |
| `rfops.h`, `ops_v6.c`, `ops_v7.c`, `ops_bsd29.c`, `ops_bsd211.c` | one operation table over each retro-fuse C API |
| `rfdrv.c` | runs a script through retro-fuse: `rfdrv-ED mkfs IMG BLOCKS ISIZE`, `rfdrv-ED run IMG SCRIPT [MODE N]`; `RF_UID=uid:gid` runs it as that user |
| `fsdrv.c` | the same script language through the filsys library, with the same fault modes |
| `rfposix.c` | the same script on a mounted directory (filsys FUSE) or on a host directory (the model) |
| `rfcmp.py` | the tests: `wave1`, `crash`, `rfault`, `semantics`, `property`, `propok`, `all` |
| `propsum.py` | the first point at which each property seed diverges |
| `realread.sh` | the three-way dump of a real disk (2.7) |
| `filsys-repro.sh` | reproducers R1-R7 for section 4 |
| `build.sh` | `build.sh RFTREE OUTDIR FILSYSTREE`: patches dskio, builds the retro-fuse objects without FUSE, and links `rfposix`, `rfdrv-*` and `fsdrv` |
| `v7ls.py` | a raw V7 inode and directory dumper, used to check results by hand |

The script language has one operation per line: `create`, `ocreat`, `write P
OFF LEN SEED`, `verify`, `trunc`, `unlink`, `mkdir`, `rmdir`, `rename`,
`link`, `chmod`, `symlink`, `hash`, `sync`.  The output is `op N TEXT =
RESULT` for each line.  This is followed by a dump: `PATH TYPE PERM NLINK SIZE
FNV-1a-64`.  The format is described in `tests/comparison/opscript.5`.  All three
drivers read it through one parser, `tests/comparison/opscript.c`, generated by hbnf
from `grammars/opscript.hbnf` (`make regen-parsers`).  A script is read whole
first, so a malformed one is refused with its line before it touches an image.
(Until 2026-12-03 each driver split lines by hand, and `rfposix` was a Python
script.)

**FUSE-sysv (`tests/comparison/fusesysv/`)**

| file | what it does |
|---|---|
| `runall.sh` | runs all of the below on copies of the real images |
| `treedump.py` | dumps a mounted tree |
| `fsdump.c` | the same dump through libfilsys (on-disk owners, no permission checks) |
| `slicecopy.c` | copies a slice out of a labelled disk, or back in |
| `readcmp.sh` | 3.1 |
| `vhbpatch.py`, `labeltests.sh` | 3.2 |
| `mkdata.py`, `ops.sh`, `writecmp.sh`, `micro.sh` | 3.3 |
| `tinode.py` | the F8 reproducer |
| `livecopy.sh` | checks images copied while still mounted |
| `umwait.sh` | unmounts and waits for the daemon to exit |
