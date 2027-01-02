# Makefile.am - filsys, a FUSE driver and disk utilities for Research Unix
# filesystem images.

# Reproducible `make dist`: a byte-identical tarball no matter when, where or by
# whom it is built, with GNU tar and gzip.  `-n` drops the gzip header
# timestamp; the dist-hook pins every file and directory mtime to a fixed epoch
# (SOURCE_DATE_EPOCH, or 0); TAR_OPTIONS takes the files in name order (not the
# order the file system gives them), the permissions 755 or 644 (not the
# builder's umask) and no user or group but 0.
GZIP_ENV = --best -n
export TAR_OPTIONS = --owner=0 --group=0 --numeric-owner --sort=name --mode=u+rw,go=rX
dist-hook:
	@find $(distdir) -exec touch -h -d @$${SOURCE_DATE_EPOCH:-0} {} +
	@find $(distdir) -exec chmod a-s {} +

# mount.filsys is a mount(8) helper (`mount -t filsys`), so it lives in sbindir;
# the disk utilities are ordinary user commands.  mount.filsys is the only
# FUSE-dependent program, so it is conditional: without a FUSE backend the
# FUSE-free core (libfilsys.a, mkfs, fsck, findfs, disklabel, test_matrix) still builds and
# `make check` works.
bin_PROGRAMS = findfs.filsys mkfs.filsys fsck.filsys disklabel.filsys extract.filsys
if HAVE_FUSE
sbin_PROGRAMS = mount.filsys
endif

# The version-agnostic library: the node-anchored core (filsys.c), its userspace
# path shell (filsys_path.c), and the on-disk backends.  Installed as
# libfilsys.a + filsys.h so other projects can link
# ancient-filesystem access directly.  The public header is namespaced to
# filsys/filsys.h so it can't collide with a generic <filsys.h>; v7fs.h is the
# internal per-format layer and stays uninstalled.  filsys.pc lets a
# consumer find both with a two-line PKG_CHECK_MODULES.
if WINDOWS
AM_CPPFLAGS = -D_FILE_OFFSET_BITS=64 -D__USE_MINGW_ANSI_STDIO=1 -I$(srcdir) -I$(srcdir)/compat/win \
	-include $(srcdir)/compat/win/posix.h
# No runtime DLLs to carry about.
AM_LDFLAGS = -static
else
AM_CPPFLAGS =
endif
if BUNDLED_SKALIBS
AM_CPPFLAGS += -I$(srcdir)/compat/skalibs/include
endif

lib_LIBRARIES = libfilsys.a

# Without an installed skalibs, the few parts the programs use are built here.
EXTRA_DIST_SKALIBS = compat/skalibs/COPYING compat/skalibs/README
if BUNDLED_SKALIBS
noinst_LIBRARIES = libskalibs.a
libskalibs_a_SOURCES = compat/skalibs/alloc.c compat/skalibs/alloc_realloc.c \
	compat/skalibs/stralloc_catb.c compat/skalibs/stralloc_free.c \
	compat/skalibs/stralloc_ready_tuned.c compat/skalibs/stralloc_readyplus_tuned.c \
	compat/skalibs/stralloc_zero.c compat/skalibs/subgetopt.c \
	compat/skalibs/include/skalibs/alloc.h compat/skalibs/include/skalibs/functypes.h \
	compat/skalibs/include/skalibs/gccattributes.h compat/skalibs/include/skalibs/genalloc.h \
	compat/skalibs/include/skalibs/sgetopt.h compat/skalibs/include/skalibs/stralloc.h
libskalibs_a_CPPFLAGS = $(AM_CPPFLAGS)
SKALIBS_LDADD = libskalibs.a
SKALIBS_DEP = libskalibs.a
else
SKALIBS_LDADD = $(SKALIBS_LIBS)
SKALIBS_DEP =
endif
libfilsys_a_SOURCES = filsys.c filsys_path.c filsys.h filsys_engine.h filsys_sys.h filsys_ops.h filsys_common.h filsys_format.c filsys_names.c filsys_detect.c filsys_mkfs.c blocktree.c byteorder.c byteorder.h check.c check.h check_query.c instrument.c instrument.h v1fs.c v1fs.h v7fs.c v7fs.h pdp7fs.c pdp7fs.h dir_fixed.c dir_var.c ffsfs.c ffs.h alloc_ffs.c ffs_mkfs.c alloc_freelist.c alloc_v8bitmap.c filsys_alloc_user.c public.c label.c filsys_dev.c filsys_sandbox.h unixpc.c unixpc.h unixpc_iv.h
if WINDOWS
libfilsys_a_SOURCES += compat/win/posix.c
endif
EXTRA_DIST_WIN = compat/win/posix.h compat/win/posix.c compat/win/sys/ioctl.h compat/win/sys/queue.h compat/win/sys/uio.h
libfilsys_a_CFLAGS = -std=c17 -Wall -Wextra -Wshadow
filsysincludedir = $(includedir)/filsys
filsysinclude_HEADERS = filsys.h
pkgconfigdir = $(libdir)/pkgconfig
pkgconfig_DATA = filsys.pc

# mount.filsys is a mount(8) helper (`mount -t filsys`), so it lives in sbindir.
# The callback bodies are FUSE-free (fuse_core.c); exactly one adapter is
# compiled: fuseops_ll.c (the low-level API: libfuse 3 on Linux, the FreeBSD
# family and macFUSE; FUSE 2's form on OpenBSD), fuseops_openbsd.c (FUSE2's
# path API: --with-fuse-api=path, or a libfuse 2 with no low-level API),
# or fuseops.c (the FUSE3 path API: NetBSD's librefuse, or
# --with-fuse-api=path).
if HAVE_WINFSP
mount_filsys_SOURCES = mount.filsys.c fuse_core.c fuse_core.h fuseops_winfsp.c
else
if HAVE_FUSE_LL
mount_filsys_SOURCES = mount.filsys.c fuse_core.c fuse_core.h fuseops_ll.c
else
if HAVE_FUSE2
mount_filsys_SOURCES = mount.filsys.c fuse_core.c fuse_core.h fuseops_common.c fuseops_common.h fuseops_openbsd.c
else
mount_filsys_SOURCES = mount.filsys.c fuse_core.c fuse_core.h fuseops_common.c fuseops_common.h fuseops.c
endif
endif
endif
# C17, not C23: Microsoft's toolchain tops out at C17, so we match.
mount_filsys_CFLAGS = -std=c17 -Wall -Wextra -Wshadow
# FUSE_USE_VERSION (35 or 26) comes from configure, never from a source file.
mount_filsys_CPPFLAGS = $(AM_CPPFLAGS) $(FUSE_CPPFLAGS) $(FUSE_CFLAGS)
# FUSE's high-level API runs single-threaded here (main passes -s) because the
# in-core superblock is shared state; a second thread would race on nfree/free[].
# No -lpthread is needed.
mount_filsys_LDADD = libfilsys.a $(FUSE_LIBS) $(SKALIBS_LDADD)
mount_filsys_DEPENDENCIES = libfilsys.a $(SKALIBS_DEP)
if HAVE_WINFSP
# The functions of WinFsp's DLL that fuseops_winfsp.c test.ps1 calls.
mount_filsys_DEPENDENCIES += libwinfsp-delay.a
libwinfsp-delay.a: Makefile
	{ echo 'LIBRARY $(WINFSP_DLL)'; echo EXPORTS; \
	  for f in main_real get_context opt_add_arg opt_free_args; do \
	    echo fsp_fuse_$$f; \
	  done; } > winfsp-delay.def
	$(DLLTOOL) -d winfsp-delay.def -y $@
CLEANFILES = libwinfsp-delay.a winfsp-delay.def
endif

if HAVE_OPENBSD_DISKLABEL
disklabel_filsys_SOURCES = disklabel.filsys.c label_incore_openbsd.c \
	filsys_getopt.c filsys_getopt.h
else
disklabel_filsys_SOURCES = disklabel.filsys.c label_incore_none.c \
	filsys_getopt.c filsys_getopt.h
endif
EXTRA_disklabel_filsys_SOURCES = label_incore_openbsd.c label_incore_none.c
disklabel_filsys_LDADD = libfilsys.a $(SKALIBS_LDADD)
disklabel_filsys_DEPENDENCIES = libfilsys.a $(SKALIBS_DEP)

extract_filsys_SOURCES = extract.filsys.c
extract_filsys_LDADD = libfilsys.a $(SKALIBS_LDADD)
extract_filsys_DEPENDENCIES = libfilsys.a $(SKALIBS_DEP)
extract_filsys_CFLAGS = -std=c17 -Wall -Wextra -Wshadow

findfs_filsys_SOURCES = findfs.filsys.c
findfs_filsys_LDADD = libfilsys.a $(SKALIBS_LDADD)
findfs_filsys_DEPENDENCIES = libfilsys.a $(SKALIBS_DEP)
findfs_filsys_CFLAGS = -std=c17 -Wall -Wextra -Wshadow

# the -l bad-block list is read by a parser generated from grammars/badblocks.hbnf (committed;
# hbnf is not needed to build: see make regen-parsers below)
mkfs_filsys_SOURCES = mkfs.filsys.c filsys_getopt.c filsys_getopt.h badblocks_list.c badblocks_list.h hbnf_conf.c hbnf_conf.h hbnf_skalibs.c hbnf_skalibs.h
mkfs_filsys_LDADD = libfilsys.a $(SKALIBS_LDADD)
mkfs_filsys_DEPENDENCIES = libfilsys.a $(SKALIBS_DEP)
mkfs_filsys_CFLAGS = -std=c17 -Wall -Wextra -Wshadow

fsck_filsys_SOURCES = fsck_main.c fsck.filsys.c filsys_getopt.c filsys_getopt.h badblocks_list.c badblocks_list.h hbnf_conf.c hbnf_conf.h hbnf_skalibs.c hbnf_skalibs.h
fsck_filsys_LDADD = libfilsys.a $(SKALIBS_LDADD)
fsck_filsys_DEPENDENCIES = libfilsys.a $(SKALIBS_DEP)
fsck_filsys_CFLAGS = -std=c17 -Wall -Wextra -Wshadow

dist_man_MANS = filsys.3 filsys.5 disklabel.filsys.1 mount.filsys.1 findfs.filsys.1 mkfs.filsys.1 fsck.filsys.1 extract.filsys.1

# tests/comparison: the comparison drivers (docs/comparison.md), not built by make; their script
# parser is generated from grammars/opscript.hbnf and documented in tests/comparison/opscript.5.
EXTRA_DIST = $(EXTRA_DIST_WIN) $(EXTRA_DIST_SKALIBS) fuseops_winfsp.c test.ps1 grammars/badblocks.hbnf grammars/opscript.hbnf tests/comparison \
	tools/regen-parsers.sh tools/check-kernel-includes.sh tools/check-ufs.sh test.sh \
	tools/judge/age-images.sh tools/judge/compare.sh tools/judge/damage.sh tools/judge/format-matrix.py tools/judge/freebsd-hash.sh tools/judge/freecounts-guest.sh tools/judge/gen-images.sh tools/judge/next-label.c tools/judge/next-label.sh tools/judge/retrobsd.sh tools/judge/retrobsd-guest.sh tools/judge/run-guest.sh tools/judge/snapshot.sh tools/judge/fixclock.c \
	tools/ci-local/Dockerfile tools/ci-local/run.sh tools/ci-local/binfmt.sh fetch.sh VERSIONING.md ROADMAP.md \
	MANIFEST.kernel tools/check-kernel-engine.sh tools/openbsd-drop.sh \
	src/openbsd/README src/openbsd/registration.diff src/openbsd/test.sh \
	src/linux/README src/linux/Kbuild src/linux/unixfs.h src/linux/unixfs.5 \
	src/linux/unixfs_super.c src/linux/unixfs_inode.c src/linux/unixfs_kern.c \
	src/linux/test.sh tools/linux-drop.sh tools/wine-test.sh \
	src/openbsd/sys/unixfs/unixfs.h src/openbsd/sys/unixfs/unixfs_kern.c \
	src/openbsd/sys/unixfs/unixfs_vfsops.c src/openbsd/sys/unixfs/unixfs_vnops.c \
	src/openbsd/sbin/mount_unixfs/Makefile \
	src/openbsd/sbin/mount_unixfs/mount_unixfs.c \
	src/openbsd/sbin/mount_unixfs/mount_unixfs.8 \
	src/openbsd/sbin/newfs_unixfs/Makefile \
	src/openbsd/sbin/newfs_unixfs/config.h \
	src/openbsd/sbin/newfs_unixfs/newfs_unixfs.8 \
	src/openbsd/sbin/disklabel_unixfs/Makefile \
	src/openbsd/sbin/disklabel_unixfs/config.h \
	src/openbsd/sbin/disklabel_unixfs/disklabel_unixfs.8 \
	src/openbsd/sbin/fsck_unixfs/Makefile \
	src/openbsd/sbin/fsck_unixfs/config.h \
	src/openbsd/sbin/fsck_unixfs/fsck_unixfs.c \
	src/openbsd/sbin/fsck_unixfs/fsck_unixfs.8 \
	conformance/fuse-conformance.c conformance/fuse-conformance-fuse2.c \
	conformance/conformance-client.c conformance/run.sh \
	fuzz/filsys-fuzz.c

# `make check` always runs test_matrix, which exercises every backend through
# the library (no FUSE): create/write/read/truncate/delete at sizes straddling
# each format's direct-block and max-file boundaries, then fsck and require
# errors=0.  It runs wherever the tools build.
#
# The end-to-end FUSE smoke test (test.sh) is opt-in: it mounts a real V7 disk
# image and needs rp06-0.disk (./fetch.sh) plus a working /dev/fuse.  Enable it
# with `./configure --enable-image-tests`; when enabled it *fails* -- rather
# than skip -- if the image is absent, so the suite can't silently pass having
# only run half its tests.
# test_matrix forks, so it does not build for Windows, where tools/wine-test.sh
# and test.ps1 are the tests.
if WINDOWS
TESTS =
check_PROGRAMS =
else
TESTS = test_matrix test_api
check_PROGRAMS = test_matrix test_api
# A program that sees filsys.h and nothing else of the library.
test_api_SOURCES = tests/api.c
test_api_LDADD = libfilsys.a $(SKALIBS_LDADD)
test_api_DEPENDENCIES = libfilsys.a $(SKALIBS_DEP)
test_api_CFLAGS = -std=c17 -Wall -Wextra -Wshadow
endif
# check_PROGRAMS are not built by `make` (all), which left a stale test_matrix
# to produce false greens after an edit to the library.  Build the test programs
# with `all` too, so `make && ./test_matrix` tests the code just built.
all-local: $(check_PROGRAMS)
test_matrix_SOURCES = test_matrix.c test_matrix.h test_check.c test_faults.c \
	test_label.c test_tools.c test_ufs.c test_unixpc.c
test_matrix_LDADD = libfilsys.a
# test_matrix shells out to ./mkfs.filsys, ./fsck.filsys and ./findfs.filsys, so
# building the test must also build those tools.  `make check` already gets them
# via check-am: all-am, but a bare `make test_matrix && ./test_matrix` (the fast
# developer-iteration path) would otherwise fail for a missing mkfs/fsck/findfs.
test_matrix_DEPENDENCIES = libfilsys.a mkfs.filsys fsck.filsys findfs.filsys extract.filsys
test_matrix_CFLAGS = -std=c17 -Wall -Wextra -Wshadow

# The slow soak (fault injection, crash-prefix enumeration, property sequences)
# is gated by FILSYS_SLOW_TESTS inside test_matrix; configure sets -- or clears
# -- the var via --enable-slow-tests, so `make check` is a fast gate by default.
AM_TESTS_ENVIRONMENT = $(SLOW_TESTS_ENV) $(FUSE_TEST_ENV)

if TEST_KERNEL
TESTS += tools/check-kernel-includes.sh
endif
if TEST_UFS
TESTS += tools/check-ufs.sh
endif

if ENABLE_IMAGE_TESTS
TESTS += test.sh
# test.sh's fstat/ftruncate-on-unlinked-open probe.  It exercises the FUSE
# boundary (the layer where that bug lived) through a live mount, so it is built
# only with the image tests; test.sh runs it while the copy is mounted.
check_PROGRAMS += test_fuse_unlink_open
test_fuse_unlink_open_SOURCES = test_fuse_unlink_open.c
test_fuse_unlink_open_CFLAGS = -std=c17 -Wall -Wextra -Wshadow
endif

# Every test left out is named on the console with the reason: those never
# queued for this system or configuration, those that skipped themselves, and
# the single cases the queued tests skipped.
check-local: check-TESTS
	@echo "--- not tested here ---"
if WINDOWS
	@echo "skip test_matrix: it needs fork(); tools/wine-test.sh and test.ps1 are the Windows tests"
endif
if !TEST_KERNEL
	@echo "skip tools/check-kernel-includes.sh: there is no driver of ours for this kernel"
endif
if !TEST_UFS
	@echo "skip tools/check-ufs.sh: it needs Linux and GNU tools"
endif
if !ENABLE_IMAGE_TESTS
	@echo "skip test.sh: needs ./configure --enable-image-tests, rp06-0.disk and FUSE"
endif
if !ENABLE_ORACLE_TESTS
	@echo "skip test_oracle: needs ./configure --enable-oracle-tests and simh"
endif
	@for t in $(TESTS); do \
	    b=$$t; test -f $$b.log || b=`echo $$t | sed 's/\.sh$$//'`; \
	    test -f $$b.log || continue; \
	    grep -q '^:test-result: SKIP' $$b.trs && echo "skip $$t: `grep -v '^SKIP\|^$$' $$b.log | tail -1`"; \
	    grep -E '^ *skip' $$b.log | sed 's/^ *//' | sort -u; \
	done; true

# The external-oracle test (test_oracle) writes a hard-linked directory into a
# V7 image and validates it with the *historical* icheck/dcheck under simh, via
# the `prebsd` driver (sibling repo; $PREBSD overrides its path).  It needs
# rp06-0.disk, prebsd, and the `pdp11` simh binary, so it is a separate opt-in
# (--enable-oracle-tests); when enabled it *fails* rather than skips on a
# missing prerequisite, so an explicitly-enabled run cannot pass silently.
if ENABLE_ORACLE_TESTS
TESTS += test_oracle
check_PROGRAMS += test_oracle
test_oracle_SOURCES = test_oracle.c
test_oracle_LDADD = libfilsys.a
test_oracle_CFLAGS = -std=c17 -Wall -Wextra -Wshadow
endif

# The libFuzzer harnesses (fuzz/): the read path, the write path, and the
# program that makes their seed corpus.  Built only with --enable-fuzzing, and
# never installed.  The per-target CFLAGS *replace* the global CFLAGS, so they
# carry -fsanitize=fuzzer plus the address/undefined sanitizers; the library is
# instrumented by the same sanitizers passed in the global CFLAGS at configure
# time (see configure.ac).
EXTRA_DIST += fuzz/filsys-fuzz-write.c \
	fuzz/filsys-fuzz-seeds.c fuzz/stage.c fuzz/stage.h
if ENABLE_FUZZING
noinst_PROGRAMS = filsys-fuzz filsys-fuzz-write filsys-fuzz-seeds
fuzz_cflags = -std=c17 -Wall -Wextra -Wshadow \
	-O1 -g -fsanitize=fuzzer,address,undefined \
	-fno-sanitize-recover=undefined -fno-omit-frame-pointer
filsys_fuzz_SOURCES = fuzz/filsys-fuzz.c fuzz/stage.c
filsys_fuzz_LDADD = libfilsys.a
filsys_fuzz_CFLAGS = $(fuzz_cflags)
filsys_fuzz_write_SOURCES = fuzz/filsys-fuzz-write.c fuzz/stage.c
filsys_fuzz_write_LDADD = libfilsys.a
filsys_fuzz_write_CFLAGS = $(fuzz_cflags)
filsys_fuzz_seeds_SOURCES = fuzz/filsys-fuzz-seeds.c
filsys_fuzz_seeds_LDADD = libfilsys.a
filsys_fuzz_seeds_CFLAGS = -std=c17 -Wall -Wextra -Wshadow \
	-O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer
endif

# `make fuzz` seeds a corpus and runs each target for FUZZ_TIME seconds.  It
# needs the sanitizer-instrumented library (configure CFLAGS) for full
# coverage.  What the fuzzers find is kept in tmp/corpus-*.
FUZZ_TIME = 60
FUZZ_RUN = -max_total_time=$(FUZZ_TIME) -max_len=262144 -timeout=25 \
	-print_final_stats=1
.PHONY: fuzz
fuzz: filsys-fuzz filsys-fuzz-write filsys-fuzz-seeds
	$(MKDIR_P) tmp/corpus-read tmp/corpus-write
	./filsys-fuzz-seeds tmp/seeds-read tmp/seeds-write
	TMPDIR=tmp ./filsys-fuzz $(FUZZ_RUN) tmp/corpus-read tmp/seeds-read
	TMPDIR=tmp ./filsys-fuzz-write $(FUZZ_RUN) tmp/corpus-write tmp/seeds-write

# Check every checksum the packaging pins (sha256, sha512, blake2s, size)
# against the release's tarball, made again here: from the tag v$(VERSION) if
# there is one, since the checksums are committed after it, else from this tree.
# This is the guard against the tag/checksum drift that bit us twice.
.PHONY: release-check
release-check:
	@set -e; d='$(abs_builddir)/tmp/release-check'; rm -rf "$$d"; mkdir -p "$$d"; \
	if git -C '$(srcdir)' rev-parse -q --verify 'refs/tags/v$(VERSION)' >/dev/null 2>&1; then \
	  echo "release-check: the tarball of tag v$(VERSION)"; \
	  git -C '$(srcdir)' archive 'v$(VERSION)' | tar -xf - -C "$$d"; \
	  (cd "$$d" && ./configure >configure.out && $(MAKE) dist >dist.out 2>&1); \
	else \
	  echo "release-check: no tag v$(VERSION): the tarball of this tree"; \
	  $(MAKE) dist >"$$d/dist.out" 2>&1; cp '$(distdir).tar.gz' "$$d/"; \
	fi
	@t=tmp/release-check/$(distdir).tar.gz; fail=0; \
	sha256=$$(sha256sum $$t | awk '{print $$1}'); \
	sha512=$$(sha512sum $$t | awk '{print $$1}'); \
	blake2s=$$(openssl dgst -blake2s256 $$t 2>/dev/null | sed 's/.*= //'); \
	size=$$(stat -c %s $$t); \
	fb_sha=$$(awk '/^SHA256 \(/{print $$4}' '$(srcdir)'/packaging/freebsd/distinfo); \
	fb_sz=$$(awk '/^SIZE \(/{print $$4}' '$(srcdir)'/packaging/freebsd/distinfo); \
	nb_sha=$$(awk '/^SHA512 \(/{print $$4}' '$(srcdir)'/packaging/netbsd/distinfo); \
	nb_b2=$$(awk '/^BLAKE2s \(/{print $$4}' '$(srcdir)'/packaging/netbsd/distinfo); \
	nb_sz=$$(awk '/^Size \(/{print $$4}' '$(srcdir)'/packaging/netbsd/distinfo); \
	al_sha=$$(sed -n 's/.*sha512sums="\([0-9a-f]*\).*/\1/p' '$(srcdir)'/packaging/alpine/APKBUILD); \
	pk_sha=$$(sed -n "s/.*sha256sums=('\([0-9a-f]*\)'.*/\1/p" '$(srcdir)'/packaging/PKGBUILD); \
	gh_sha=$$(awk '/^SHA256 \(/{print $$4}' '$(srcdir)'/packaging/ghostbsd/distinfo); \
	gh_sz=$$(awk '/^SIZE \(/{print $$4}' '$(srcdir)'/packaging/ghostbsd/distinfo); \
	for pair in \
	  "$$sha256:$$fb_sha:sha256/freebsd" "$$sha256:$$gh_sha:sha256/ghostbsd" \
	  "$$sha256:$$pk_sha:sha256/arch" \
	  "$$sha512:$$nb_sha:sha512/netbsd" "$$sha512:$$al_sha:sha512/alpine" \
	  "$$blake2s:$$nb_b2:blake2s/netbsd" \
	  "$$size:$$fb_sz:size/freebsd" "$$size:$$gh_sz:size/ghostbsd" \
	  "$$size:$$nb_sz:size/netbsd"; do \
	  want=$${pair%%:*}; rest=$${pair#*:}; got=$${rest%%:*}; name=$${rest#*:}; \
	  if [ "$$want" = "$$got" ]; then echo "  ok    $$name"; \
	  else echo "  FAIL  $$name (want $$want, got $$got)" >&2; fail=1; fi; \
	done; \
	[ $$fail = 0 ] && echo "release-check: OK" || { echo "release-check: MISMATCH" >&2; exit 1; }

# Regenerate the parsers from their grammars (a maintainer's job, never part of `all`):
#     make regen-parsers HBNF=/path/to/hbnf HBNF_TEMPLATES=/path/to/hbnf/templates
regen-parsers:
	HBNF='$(HBNF)' HBNF_TEMPLATES='$(HBNF_TEMPLATES)' '$(srcdir)/tools/regen-parsers.sh'
.PHONY: regen-parsers

# Compile the engine (MANIFEST.kernel) as the OpenBSD kernel compiles its own
# files: freestanding, -Werror, no frame over 2047 bytes.  Needs an OpenBSD
# source tree's sys directory:  make check-kernel-engine OPENBSD_SYS=/usr/src/sys
check-kernel-engine:
	@test -n '$(OPENBSD_SYS)' || { echo 'set OPENBSD_SYS to an OpenBSD sys directory'; exit 1; }
	'$(srcdir)/tools/check-kernel-engine.sh' '$(OPENBSD_SYS)'
.PHONY: check-kernel-engine

# Put the unixfs driver (src/openbsd) and the engine into an OpenBSD source
# tree:  make openbsd-drop SRC=/usr/src   (src/openbsd/README).
openbsd-drop:
	@test -n '$(SRC)' || { echo 'set SRC to an OpenBSD source tree'; exit 1; }
	'$(srcdir)/tools/openbsd-drop.sh' '$(SRC)'
.PHONY: openbsd-drop
