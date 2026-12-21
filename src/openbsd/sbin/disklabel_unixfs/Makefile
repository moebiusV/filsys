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
		check.c \
		instrument.c \
		filsys_alloc_user.c \
		label.c \
		filsys_dev.c \
		unixpc.c
FILSYS_HDRS=	unixpc.h unixpc_iv.h filsys_sandbox.h

ENGINE=	${.CURDIR}/../../sys/unixfs/engine
ENGINE_SRCS!=	grep '\.c$$' ${ENGINE}/MANIFEST.kernel

SRCS=	${FILSYS_SRCS} ${ENGINE_SRCS}
CFLAGS+= -std=c17 -Wall -I${.CURDIR} -I${ENGINE}
.PATH:	${ENGINE}

.include <bsd.prog.mk>
