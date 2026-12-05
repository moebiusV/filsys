#	mount_unixfs: mount an early UNIX file system with the unixfs driver.
#	SPDX-License-Identifier: ISC

PROG=	mount_unixfs
SRCS=	mount_unixfs.c getmntopts.c
MAN=	mount_unixfs.8

MOUNT=	${.CURDIR}/../mount
CFLAGS+= -I${MOUNT}
.PATH:	${MOUNT}

.include <bsd.prog.mk>
