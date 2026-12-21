#	newfs_unixfs: make an early UNIX file system.
#	SPDX-License-Identifier: ISC
#
#	The program is filsys's mkfs.filsys.  FILSYS_SRCS and FILSYS_HDRS, its files
#	outside the engine, are copied here by tools/openbsd-drop.sh, which
#	reads these two lists from this Makefile; the engine is the kernel's
#	copy in sys/unixfs/engine, named by its MANIFEST.kernel.

PROG=	newfs_unixfs
MAN=	newfs_unixfs.8

FILSYS_SRCS=	mkfs.filsys.c \
		badblocks_list.c \
		hbnf_conf.c \
		filsys_path.c \
		filsys_mkfs.c \
		ffs_mkfs.c \
		check.c \
		instrument.c \
		filsys_alloc_user.c \
		label.c \
		filsys_dev.c \
		unixpc.c
FILSYS_HDRS=	badblocks_list.h hbnf_conf.h unixpc.h unixpc_iv.h filsys_sandbox.h

ENGINE=	${.CURDIR}/../../sys/unixfs/engine
ENGINE_SRCS!=	grep '\.c$$' ${ENGINE}/MANIFEST.kernel

SRCS=	${FILSYS_SRCS} ${ENGINE_SRCS}
CFLAGS+= -std=c17 -Wall -I${.CURDIR} -I${ENGINE}
.PATH:	${ENGINE}

.include <bsd.prog.mk>
