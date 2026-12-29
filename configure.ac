# configure.ac - filsys, a FUSE driver for V7 (PDP-11) filesystem images.
#
# Run `autoreconf -i` to generate `configure`, then the usual
# `./configure && make && make install`.

AC_PREREQ([2.69])
AC_INIT([filsys], [4.5.0], [david@clearbrookdistillery.com])
AC_CONFIG_SRCDIR([mount.filsys.c])
AC_CONFIG_HEADERS([config.h])
AC_CONFIG_AUX_DIR([build-aux])
AM_INIT_AUTOMAKE([-Wall subdir-objects])
# Don't try to regenerate Makefile.in from Makefile.am unless a maintainer
# explicitly asks; otherwise `git clone && ./configure && make` fails on a
# host without (the exact) automake installed.
AM_MAINTAINER_MODE([disable])
AM_SILENT_RULES([yes])

AC_PROG_CC
# pread/pwrite/flock want the platform extensions (_GNU_SOURCE on glibc);
# must precede any macro that AC_COMPILE_IFELSEs (AM_PROG_AR below).
AC_USE_SYSTEM_EXTENSIONS
# test_matrix runs two threads; older libcs keep them apart
AC_SEARCH_LIBS([pthread_create], [pthread])
# 64-bit off_t (_FILE_OFFSET_BITS=64) so findfs.filsys can read a >2 GiB disk
# image on a 32-bit host; also AC_COMPILE_IFELSEs, hence after the extensions.
AC_SYS_LARGEFILE
AM_PROG_AR
# Native Windows (mingw-w64): compat/win supplies the POSIX calls it lacks, ahead
# of every file, and off_t is 64 bits in every file, config.h or not.
AC_COMPILE_IFELSE([AC_LANG_SOURCE([[
#ifndef _WIN32
#error not Windows
#endif
]])], [is_windows=yes], [is_windows=no])
AM_CONDITIONAL([WINDOWS], [test "x$is_windows" = xyes])
# A test only some systems can run is queued only there: tools/check-ufs.sh
# needs Linux, tools/check-kernel-includes.sh a kernel we have a driver for.
test_os=`uname -s 2>/dev/null`
test "x$is_windows" = xyes && test_os=Windows
AM_CONDITIONAL([TEST_UFS], [test "x$test_os" = xLinux])
AM_CONDITIONAL([TEST_KERNEL], [test "x$test_os" = xLinux || test "x$test_os" = xOpenBSD])

# On Windows the FUSE library is WinFsp's DLL.  Only its headers are needed to
# build: the import library is made here (delay-loaded, see fuseops_winfsp.c).
AC_ARG_WITH([winfsp],
    [AS_HELP_STRING([--with-winfsp=DIR],
                    [Windows: WinFsp's directory, the one holding inc/ (default: where its installer puts it)])],
    [with_winfsp=$withval], [with_winfsp=auto])
have_winfsp=no
winfsp_dir=
AS_IF([test "x$is_windows" = xyes && test "x$with_winfsp" != xno], [
    AS_CASE([$with_winfsp],
        [auto|yes], [for d in "C:/Program Files (x86)/WinFsp" "/c/Program Files (x86)/WinFsp" \
                              "/mnt/c/Program Files (x86)/WinFsp"; do
                        AS_IF([test -f "$d/inc/fuse/fuse.h"], [winfsp_dir=$d; break])
                    done],
        [AS_IF([test -f "$with_winfsp/inc/fuse/fuse.h"], [winfsp_dir=$with_winfsp])])
    AC_CHECK_TOOL([DLLTOOL], [dlltool], [no])
    AS_IF([test -n "$winfsp_dir" && test "x$DLLTOOL" != xno], [have_winfsp=yes],
          [test "x$with_winfsp" != xauto],
          [AC_MSG_ERROR([--with-winfsp: inc/fuse/fuse.h or dlltool was not found])])
    WINFSP_DLL=winfsp-x86.dll
    AC_COMPILE_IFELSE([AC_LANG_SOURCE([[
#ifndef __x86_64__
#error not x86-64
#endif
]])], [WINFSP_DLL=winfsp-x64.dll])
    AC_COMPILE_IFELSE([AC_LANG_SOURCE([[
#ifndef __aarch64__
#error not ARM64
#endif
]])], [WINFSP_DLL=winfsp-a64.dll])
])
AC_SUBST([WINFSP_DLL])
AM_CONDITIONAL([HAVE_WINFSP], [test "x$have_winfsp" = xyes])
AC_PROG_RANLIB

# ---------------------------------------------------------------------------
# FUSE backend.
#
# --with-fuse=auto|fuse3|fuse2 picks the API level; auto prefers fuse3 (every
# platform but OpenBSD ships it; DragonFly excepted, below) and falls back to fuse2.  Each level probes in
# order: pkg-config, then a bare header + link search (the only path that finds
# OpenBSD's base libfuse and NetBSD's librefuse, neither of which ships a .pc
# file), then -- for fuse3 only -- the local ./fetch.sh headers so a no-root
# build still works.
#
# FUSE_USE_VERSION is the one -D the <fuse.h> API mandates before inclusion, so
# configure sets it into AM_CPPFLAGS, never a source file.  Its encoding changed
# at 3.10 (maj*10+min -> maj*100+min), so 35 means 3.5 and 26 means 2.6.  Never
# emit -l: (GNU-ld syntax that fails on the BSD linkers).
# ---------------------------------------------------------------------------
AC_ARG_WITH([fuse],
    [AS_HELP_STRING([--with-fuse=auto|fuse3|fuse2],
                    [FUSE API level to build against (default: auto)])],
    [with_fuse=$withval], [with_fuse=auto])
AS_CASE([$with_fuse], [yes], [with_fuse=auto], [auto|fuse3|fuse2|no], [],
    [AC_MSG_ERROR([--with-fuse must be auto, fuse3 or fuse2])])

have_fuse3=no
have_fuse2=no
have_fuse_darwin=no
have_refuse=no

# DragonFly's kernel holds mount(2) until the daemon answers FUSE_INIT, and its
# libfuse3 waits for mount_fusefs first, so the two deadlock: auto takes fuse2.
AC_COMPILE_IFELSE([AC_LANG_SOURCE([[
#ifndef __DragonFly__
#error not DragonFly
#endif
]])], [is_dragonfly=yes], [is_dragonfly=no])
want_fuse=$with_fuse
AS_IF([test "x$want_fuse" = xauto && test "x$is_dragonfly" = xyes],
    [want_fuse=fuse2])

AS_IF([test "x$is_windows" = xyes], [want_fuse=no; have_fuse3=no])

# fuse3 (explicit, or the first choice under auto).
AS_IF([test "x$want_fuse" = xauto || test "x$want_fuse" = xfuse3], [
    PKG_CHECK_MODULES([FUSE3], [fuse3 >= 3.0],
        [have_fuse3=yes], [have_fuse3=no])
    AS_IF([test "x$have_fuse3" = xno], [
        # No fuse3.pc: probe the header directly.  The standard FUSE3 location
        # is fuse3/fuse.h; NetBSD's librefuse ships the FUSE3 API at fuse.h (no
        # subdir).  Both require FUSE_USE_VERSION, and a FUSE3-only op
        # (write_buf) tells a FUSE3 fuse.h apart from OpenBSD's FUSE2 one.
        AC_COMPILE_IFELSE(
            [AC_LANG_PROGRAM(
                [#define FUSE_USE_VERSION 35
#include <fuse3/fuse.h>],
                [struct fuse_operations o = {0}; o.write_buf = 0; (void)o;])],
            [fuse3_hdr=yes],
            [AC_COMPILE_IFELSE(
                [AC_LANG_PROGRAM(
                    [#define FUSE_USE_VERSION 35
#include <fuse.h>],
                    [struct fuse_operations o = {0}; o.write_buf = 0; (void)o;])],
                [fuse3_hdr=yes],
                [fuse3_hdr=no])])
        AS_IF([test "x$fuse3_hdr" = xyes], [
            save_LIBS=$LIBS
            fuse3_libs=""
            AC_SEARCH_LIBS([fuse_main], [fuse3 fuse],
                [have_fuse3=yes], [have_fuse3=no])
            AS_IF([test "x$have_fuse3" = xyes], [
                AS_IF([test "x$ac_cv_search_fuse_main" = "xnone required"],
                    [fuse3_libs=""], [fuse3_libs="$ac_cv_search_fuse_main"])
            ])
            AS_IF([test "x$have_fuse3" = xno], [
                # NetBSD's librefuse defines fuse_main as a static-inline in
                # <fuse.h> (over __fuse_main), so the symbol is not in the
                # library; librefuse needs -lpuffs.  Link a real fuse_main()
                # call through the header, the way a user would.
                LIBS="$save_LIBS -lrefuse -lpuffs"
                AC_LINK_IFELSE(
                    [AC_LANG_PROGRAM(
                        [#define FUSE_USE_VERSION 35
#include <fuse.h>],
                        [return fuse_main(0, (char **)0,
                             (const struct fuse_operations *)0, (void *)0);])],
                    [have_fuse3=yes; have_refuse=yes; fuse3_libs="-lrefuse -lpuffs"],
                    [have_fuse3=no])
            ])
            AS_IF([test "x$have_fuse3" = xyes], [
                FUSE3_LIBS="$fuse3_libs"
                FUSE3_CFLAGS=""
            ])
            LIBS=$save_LIBS
        ])
    ])
    AS_IF([test "x$have_fuse3" = xno], [
        # No system fuse3: use the local ./fetch.sh headers if present (and
        # only if present, so OpenBSD -- which has no fuse3 at all -- falls
        # through to the fuse2 probe below instead of claiming fuse3 here).
        AS_IF([test -f "$srcdir/fuselib/usr/include/fuse3/fuse.h"], [
            FUSE3_CFLAGS="-I\$(top_srcdir)/fuselib/usr/include/fuse3"
            FUSE3_LIBS="-L\$(top_srcdir)/fuselib/lib -lfuse3"
            have_fuse3=yes
            AC_MSG_WARN([fuse3.pc not found: using local headers from ./fetch.sh])
        ])
    ])
])

# fuse2 (explicit, or the fallback under auto after fuse3 failed).
AS_IF([test "x$want_fuse" = xfuse2 || { test "x$have_fuse3" = xno && test "x$want_fuse" != xno; }], [
    PKG_CHECK_MODULES([FUSE2], [fuse],
        [have_fuse2=yes], [have_fuse2=no])
    AS_IF([test "x$have_fuse2" = xno], [
        AC_CHECK_HEADER([fuse.h],
            [save_LIBS=$LIBS
             AS_UNSET([ac_cv_search_fuse_main])
             AC_SEARCH_LIBS([fuse_main], [fuse refuse],
                 [have_fuse2=yes], [have_fuse2=no])
             AS_IF([test "x$have_fuse2" = xyes], [
                 AS_IF([test "x$ac_cv_search_fuse_main" = "xnone required"],
                     [FUSE2_LIBS=""], [FUSE2_LIBS="$ac_cv_search_fuse_main"])
                 FUSE2_CFLAGS=""
             ])
             LIBS=$save_LIBS],
            [have_fuse2=no])
    ])
])

AS_IF([test "x$have_fuse3" = xno && test "x$have_fuse2" = xno && test "x$is_windows" = xno], [
    AC_MSG_WARN([no FUSE backend found; mount.filsys will not be built (install libfuse3-dev or libfuse-dev, or use --with-fuse=fuse3|fuse2)])
])

AM_CONDITIONAL([HAVE_FUSE], [test "x$have_fuse3" = xyes || test "x$have_fuse2" = xyes || test "x$have_winfsp" = xyes])

# Normalise onto one variable set, and pick the FUSE_USE_VERSION -D.
AS_IF([test "x$have_winfsp" = xyes], [
    FUSE_CFLAGS="-I'$winfsp_dir/inc/fuse'"
    FUSE_LIBS="libwinfsp-delay.a"
    FUSE_CPPFLAGS="-DFUSE_USE_VERSION=26"
], [test "x$have_fuse3" = xyes], [
    FUSE_CFLAGS="$FUSE3_CFLAGS"
    FUSE_LIBS="$FUSE3_LIBS"
    FUSE_CPPFLAGS="-DFUSE_USE_VERSION=35"
], [
    FUSE_CFLAGS="$FUSE2_CFLAGS"
    FUSE_LIBS="$FUSE2_LIBS"
    FUSE_CPPFLAGS="-DFUSE_USE_VERSION=26"
])

AM_CONDITIONAL([HAVE_FUSE2], [test "x$have_fuse2" = xyes])

# macFUSE's fuse3 is not Linux/BSD fuse3: its getattr/readdir take
# struct fuse_darwin_attr and statfs takes struct statfs.  Detect that API (not
# the OS): only the low-level adapter is written for it.  A plain Linux/BSD
# libfuse3 has no such type, and fuseops.c serves it too.
AS_IF([test "x$have_fuse3" = xyes], [
    save_CPPFLAGS=$CPPFLAGS
    CPPFLAGS="$FUSE_CPPFLAGS $FUSE_CFLAGS $CPPFLAGS"
    AC_COMPILE_IFELSE(
        [AC_LANG_PROGRAM([#include <fuse.h>],
                         [struct fuse_darwin_attr a; (void)a;])],
        [have_fuse_darwin=yes], [have_fuse_darwin=no])
    CPPFLAGS=$save_CPPFLAGS
])

# libfuse 3's low-level API (fuse_lowlevel.h) gives the kernel one node per
# inode, so the names of a hard link share it: FreeBSD's fusefs needs that to
# make a link at all, and no other name goes stale (F5 of docs/comparison.md).
# macFUSE has it too, and with FUSE_DARWIN_ENABLE_EXTENSIONS=0 it takes the
# plain libfuse types (struct stat, fuse_entry_param, statvfs), so the same
# adapter serves it.  OpenBSD's libfuse has had FUSE 2's low-level API since
# 2026 (OpenBSD 8.0: fuse_lowlevel_new, fuse_mount's channel, a rename with
# no flags), and the adapter has that form too.  NetBSD's librefuse and
# FUSE-T have no low-level API and stay on the path API (fuseops*.c).
#
# --with-fuse-api=auto|lowlevel|path: auto takes the low-level API where it
# is found; path keeps the path adapters (macFUSE's fuse3 has none);
# lowlevel fails if the API is missing.
AC_ARG_WITH([fuse-api],
    [AS_HELP_STRING([--with-fuse-api=auto|lowlevel|path],
                    [libfuse API mount.filsys uses (default: auto)])],
    [with_fuse_api=$withval], [with_fuse_api=auto])
AS_CASE([$with_fuse_api], [auto|lowlevel|path], [],
    [AC_MSG_ERROR([--with-fuse-api must be auto, lowlevel or path])])
have_fuse_ll=no
fuse_ll_cppflags=""
AS_IF([test "x$have_fuse_darwin" = xyes],
    [fuse_ll_cppflags="-DFUSE_DARWIN_ENABLE_EXTENSIONS=0"])
AS_IF([test "x$have_fuse2" = xyes && test "x$with_fuse_api" != xpath], [
    save_CPPFLAGS=$CPPFLAGS
    save_LIBS=$LIBS
    CPPFLAGS="$FUSE_CPPFLAGS $FUSE_CFLAGS $CPPFLAGS"
    LIBS="$FUSE_LIBS $LIBS"
    # FUSE 2's form: a rename without flags, setattr on a plain struct stat,
    # and a session made by fuse_lowlevel_new on fuse_mount's channel.
    AC_LINK_IFELSE(
        [AC_LANG_PROGRAM([#include <fuse_lowlevel.h>],
            [_Static_assert(_Generic(((struct fuse_lowlevel_ops *)0)->rename,
                 void (*)(fuse_req_t, fuse_ino_t, const char *, fuse_ino_t,
                          const char *): 1, default: 0),
                 "FUSE 2 rename");
             _Static_assert(_Generic(((struct fuse_lowlevel_ops *)0)->setattr,
                 void (*)(fuse_req_t, fuse_ino_t, struct stat *, int,
                          struct fuse_file_info *): 1, default: 0),
                 "plain setattr");
             struct fuse_args a = FUSE_ARGS_INIT(0, 0);
             struct fuse_lowlevel_ops o = {0};
             struct fuse_chan *ch = fuse_mount("/", &a);
             struct fuse_session *se = fuse_lowlevel_new(&a, &o, sizeof o, 0);
             fuse_session_add_chan(se, ch);
             return fuse_session_loop(se);])],
        [have_fuse_ll=yes], [have_fuse_ll=no])
    CPPFLAGS=$save_CPPFLAGS
    LIBS=$save_LIBS
])
AS_IF([test "x$have_fuse3" = xyes && test "x$have_refuse" = xno &&
       test "x$with_fuse_api" != xpath], [
    save_CPPFLAGS=$CPPFLAGS
    save_LIBS=$LIBS
    CPPFLAGS="$FUSE_CPPFLAGS $fuse_ll_cppflags $FUSE_CFLAGS $CPPFLAGS"
    LIBS="$FUSE_LIBS $LIBS"
    # setattr must take a plain struct stat: on macFUSE that proves the
    # extensions are off, and an older macFUSE without the switch fails here.
    AC_LINK_IFELSE(
        [AC_LANG_PROGRAM([#include <fuse_lowlevel.h>],
            [_Static_assert(_Generic(((struct fuse_lowlevel_ops *)0)->setattr,
                 void (*)(fuse_req_t, fuse_ino_t, struct stat *, int,
                          struct fuse_file_info *): 1, default: 0),
                 "plain setattr");
             struct fuse_args a = FUSE_ARGS_INIT(0, 0);
             struct fuse_lowlevel_ops o = {0};
             return fuse_session_new(&a, &o, sizeof o, 0) != 0;])],
        [have_fuse_ll=yes], [have_fuse_ll=no])
    CPPFLAGS=$save_CPPFLAGS
    LIBS=$save_LIBS
])
AC_MSG_CHECKING([for libfuse's low-level API])
AC_MSG_RESULT([$have_fuse_ll])
AS_IF([test "x$with_fuse_api" = xlowlevel && test "x$have_fuse_ll" = xno],
    [AC_MSG_ERROR([--with-fuse-api=lowlevel: libfuse's low-level API was not found])])
AS_IF([test "x$have_fuse_darwin" = xyes && test "x$have_fuse_ll" = xno],
    [AS_IF([test "x$with_fuse_api" = xpath],
        [AC_MSG_ERROR([--with-fuse-api=path: there is no path adapter for macFUSE's fuse3; leave the option out, or use --with-fuse=fuse2])],
        [AC_MSG_ERROR([this macFUSE's fuse3 has no usable low-level API: update macFUSE, or use --with-fuse=fuse2])])])
AS_IF([test "x$have_fuse_ll" = xyes],
    [FUSE_CPPFLAGS="$FUSE_CPPFLAGS $fuse_ll_cppflags"])
AM_CONDITIONAL([HAVE_FUSE_LL], [test "x$have_fuse_ll" = xyes])
AC_SUBST([FUSE_CFLAGS])
AC_SUBST([FUSE_LIBS])
AC_SUBST([FUSE_CPPFLAGS])

# major()/minor(): glibc >= 2.28 moved them from <sys/types.h> to
# <sys/sysmacros.h>; the BSDs and macOS still declare them in <sys/types.h>.
AC_CHECK_HEADERS([sys/sysmacros.h])

# random inode generation numbers, where libc has them (musl and Windows do not)
AC_CHECK_FUNCS([arc4random])

# OFD locks (F_OFD_SETLK/F_OFD_GETLK) are Linux-only; the BSDs and macOS have
# only POSIX record locks (F_SETLK/F_GETLK).  lock_image() picks the commands.
AC_CHECK_DECLS([F_OFD_SETLK], [], [], [[#include <fcntl.h>]])

# Which struct stat time field does this host use?  macOS has st_atimespec,
# not st_atim; the accessor objects are selected by these results, not by OS
# name.  st_birthtime is macOS-only and likewise value-level.
AC_CHECK_MEMBERS([struct stat.st_atim,
                  struct stat.st_atimespec,
                  struct stat.st_birthtime],
                 [], [], [[#include <sys/stat.h>]])

# OpenBSD's disklabel interface (its DL_* accessors, for 48-bit partitions,
# are OpenBSD's own): disklabel.filsys -k sets the in-core label through it
# (label_incore_openbsd.c); elsewhere -k is refused (label_incore_none.c).
# Linked, not only compiled: C takes an undeclared DL_SETPOFFSET for a
# function with a warning, and NetBSD, which has the rest, passed that way.
AC_LINK_IFELSE(
    [AC_LANG_PROGRAM([[#include <sys/types.h>
#include <sys/ioctl.h>
#include <sys/dkio.h>
#include <sys/disklabel.h>]],
                     [[struct disklabel lp; unsigned long c = DIOCSDINFO;
                       DL_SETPOFFSET(&lp.d_partitions[0], 0);
                       DL_SETPSIZE(&lp.d_partitions[0], 0);
                       DL_SETBSTART(&lp, 0);
                       DL_SETBEND(&lp, DL_GETDSIZE(&lp)); (void)c;]])],
    [have_openbsd_disklabel=yes], [have_openbsd_disklabel=no])
AC_MSG_CHECKING([for OpenBSD's in-core disklabel])
AC_MSG_RESULT([$have_openbsd_disklabel])
AM_CONDITIONAL([HAVE_OPENBSD_DISKLABEL], [test "x$have_openbsd_disklabel" = xyes])

# ---------------------------------------------------------------------------
# Optional end-to-end image tests (test.sh): mount a real V7 disk image through
# FUSE.  These need rp06-0.disk (./fetch.sh) and a working /dev/fuse, so they
# are off by default; --enable-image-tests turns them on, and the suite then
# *fails* (not skips) if the image is absent, so an explicitly-enabled run can
# never pass silently.
# ---------------------------------------------------------------------------
AC_ARG_ENABLE([image-tests],
    [AS_HELP_STRING([--enable-image-tests],
                    [run the FUSE image smoke test in `make check'])],
    [enable_image_tests=$enableval], [enable_image_tests=no])
AM_CONDITIONAL([ENABLE_IMAGE_TESTS], [test "x$enable_image_tests" = xyes])

# ---------------------------------------------------------------------------
# Optional external-oracle test (test_oracle): write a hard-linked directory
# into a V7 image and check it with the historical icheck/dcheck under simh via
# the prebsd driver (sibling repo).  Needs rp06-0.disk, prebsd, and pdp11; off
# by default.  When enabled the test *fails* (not skips) on a missing
# prerequisite.
# ---------------------------------------------------------------------------
AC_ARG_ENABLE([oracle-tests],
    [AS_HELP_STRING([--enable-oracle-tests],
                    [run the simh V7 oracle test (icheck/dcheck) in `make check'])],
    [enable_oracle_tests=$enableval], [enable_oracle_tests=no])
AM_CONDITIONAL([ENABLE_ORACLE_TESTS], [test "x$enable_oracle_tests" = xyes])

# ---------------------------------------------------------------------------
# The slow soak (fault injection across editions, exhaustive crash-prefix
# enumeration, property-based op sequences) is opt-in: `make check` defaults to
# a fast gate, and --enable-slow-tests sets FILSYS_SLOW_TESTS so the soak runs.
# The tests themselves live in test_matrix; the env var just selects them.
# ---------------------------------------------------------------------------
AC_ARG_ENABLE([slow-tests],
    [AS_HELP_STRING([--enable-slow-tests],
                    [run the slow fault-injection / crash-prefix / property soak in `make check`])],
    [enable_slow_tests=$enableval], [enable_slow_tests=no])
AS_IF([test "x$enable_slow_tests" = xyes],
    [SLOW_TESTS_ENV='FILSYS_SLOW_TESTS=1; export FILSYS_SLOW_TESTS;'],
    [SLOW_TESTS_ENV=''])
AC_SUBST([SLOW_TESTS_ENV])

# ---------------------------------------------------------------------------
# Test-build instrumentation (instrument.c): a block-ownership table plus a
# sequence-numbered mutation trace.  The table turns an aliasing (class-D)
# transition into an immediate report instead of a class-D finding at the next
# fsck; the trace is dumped alongside it.  A debugging aid for the soak, off by
# default so production builds pay nothing.
# ---------------------------------------------------------------------------
AC_ARG_ENABLE([instrumentation],
    [AS_HELP_STRING([--enable-instrumentation],
                    [build the library with the block-ownership table + mutation trace])],
    [enable_instrumentation=$enableval], [enable_instrumentation=no])
AS_IF([test "x$enable_instrumentation" = xyes],
    [AC_DEFINE([FILSYS_INSTRUMENT], [1], [Block-ownership table and mutation trace])])

# ---------------------------------------------------------------------------
# Optional libFuzzer harness (fuzz/filsys-fuzz.c).  --enable-fuzzing builds the
# read-path fuzz target with clang's -fsanitize=fuzzer (libFuzzer provides
# main); it is a development/corpus tool, not a shipped program, so it is off
# by default.  libFuzzer is clang-only; refuse the flag without clang rather
# than fail at compile time.  The *library* should be built with the address/
# undefined sanitizers and libFuzzer's coverage too (via CFLAGS; without
# fuzzer-no-link the fuzzer sees no edges inside the library), so a
# whole-sanitizer build is:
#   ./configure CC=clang \
#     CFLAGS="-O1 -g -fsanitize=fuzzer-no-link,address,undefined" \
#     --enable-fuzzing && make filsys-fuzz
# ---------------------------------------------------------------------------
AC_ARG_ENABLE([fuzzing],
    [AS_HELP_STRING([--enable-fuzzing],
                    [build the libFuzzer read-path harness (requires clang)])],
    [enable_fuzzing=$enableval], [enable_fuzzing=no])
# libFuzzer is clang-only (-fsanitize=fuzzer is unrecognised by gcc), so probe
# the *configured* compiler rather than assume.  The whole build must then use
# that compiler (`CC=clang`); the harness is a compile-only target, so a
# compile test is the right check (a link test would collide with libFuzzer's
# own main()).
AS_IF([test "x$enable_fuzzing" = xyes], [
    AC_LANG_PUSH([C])
    save_CFLAGS=$CFLAGS
    CFLAGS="$CFLAGS -fsanitize=fuzzer"
    AC_COMPILE_IFELSE([AC_LANG_PROGRAM([[]], [[return 0;]])],
        [have_fuzzer=yes], [have_fuzzer=no])
    CFLAGS=$save_CFLAGS
    AC_LANG_POP([C])
    AS_IF([test "x$have_fuzzer" = xno],
          [AC_MSG_ERROR([--enable-fuzzing needs a compiler with -fsanitize=fuzzer (use CC=clang)])])
])
AM_CONDITIONAL([ENABLE_FUZZING], [test "x$enable_fuzzing" = xyes])

# test_fuse_unlink_open needs to know whether truncate reaches an unlinked-open
# fd through fi->fh (real fuse3: Linux/FreeBSD/macFUSE), so an ENOENT from
# ftruncate after unlink is the path-based regression it guards -- or whether
# that handle path is unavailable, where ENOENT is the expected skip.  The
# unavailable cases differ: FUSE2 has no fi in truncate at all; NetBSD's
# librefuse delivers fi->fh to truncate on a *linked* fd (the conformance probe
# sees fi=1) but drops it once the name is unlinked, so ftruncate there returns
# ENOENT through the path fallback.
AS_IF([test "x$have_fuse3" = xyes && test "x$have_refuse" = xno],
    [FUSE_TEST_ENV='FILSYS_TRUNC_FI=1; export FILSYS_TRUNC_FI;'],
    [FUSE_TEST_ENV=''])
AC_SUBST([FUSE_TEST_ENV])

# skalibs (skarnet.org): option parsing and growable lists and strings.  An
# installed one is used (elsewhere than the compiler looks: CPPFLAGS and
# LDFLAGS); without it, the parts needed are built from compat/skalibs.
AC_ARG_WITH([bundled-skalibs],
  [AS_HELP_STRING([--with-bundled-skalibs], [build compat/skalibs even if skalibs is installed])],
  [], [with_bundled_skalibs=no])
SKALIBS_LIBS=
have_skalibs=no
AS_IF([test "x$with_bundled_skalibs" = xno],
  [AC_CHECK_HEADER([skalibs/stralloc.h],
     [save_LIBS=$LIBS
      AC_SEARCH_LIBS([stralloc_catb], [skarnet],
        [have_skalibs=yes; SKALIBS_LIBS=-lskarnet])
      LIBS=$save_LIBS])])
AC_MSG_CHECKING([which skalibs to use])
AS_IF([test $have_skalibs = yes], [AC_MSG_RESULT([the installed one])],
  [AC_MSG_RESULT([the parts in compat/skalibs])])
AM_CONDITIONAL([BUNDLED_SKALIBS], [test $have_skalibs = no])
AC_SUBST([SKALIBS_LIBS])

AC_CONFIG_FILES([Makefile
                 filsys.pc])
AC_OUTPUT
