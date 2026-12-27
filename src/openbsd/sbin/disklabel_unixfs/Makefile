#	disklabel_unixfs: read and write the labels of old disks.
#	SPDX-License-Identifier: ISC
#
#	The program is filsys's disklabel.filsys.  FILSYS_SRCS and FILSYS_HDRS, its files
#	outside the engine, are copied here by tools/openbsd-drop.sh, which
#	reads these two lists from this Makefile; the engine is the kernel's
#	copy in sys/unixfs/engine, named by its MANIFEST.kernel.

PROG=	disklabel_unixfs
MAN=	disklabel_unixfs.8

FILSYS_SRCS=	disklabel.filsys.c \
		label_incore_openbsd.c \
		filsys_path.c \
		filsys_mkfs.c ffs_mkfs.c \
		check_query.c \
		instrument.c \
		filsys_alloc_user.c \
		label.c \
		filsys_dev.c \
		unixpc.c \
		filsys_getopt.c
FILSYS_HDRS=	unixpc.h unixpc_iv.h filsys_sandbox.h filsys_getopt.h

# The parts of skalibs it uses, from filsys's compat/skalibs, which the drop
# copies to skalibs/ and include/skalibs/ here: base takes no outside library.
SKALIBS_SRCS=	subgetopt.c alloc.c alloc_realloc.c stralloc_free.c \
		stralloc_ready_tuned.c stralloc_readyplus_tuned.c \
		stralloc_zero.c
SKALIBS_HDRS=	sgetopt.h stralloc.h alloc.h gccattributes.h

ENGINE=	${.CURDIR}/../../sys/unixfs/engine
ENGINE_SRCS!=	grep '\.c$$' ${ENGINE}/MANIFEST.kernel

SRCS=	${FILSYS_SRCS} ${SKALIBS_SRCS} ${ENGINE_SRCS}
CFLAGS+= -std=c17 -Wall -I${.CURDIR} -I${ENGINE}
.PATH:	${ENGINE}
CFLAGS+= -I${.CURDIR}/include
.PATH:	${.CURDIR}/skalibs

.include <bsd.prog.mk>
