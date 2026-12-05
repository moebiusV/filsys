#	mount_unixfs: mount an early UNIX file system with the unixfs driver.
#	SPDX-License-Identifier: ISC

PROG=	mount_unixfs
SRCS=	mount_unixfs.c getmntopts.c
MAN=	mount_unixfs.8

MOUNT=	${.CURDIR}/../mount
CFLAGS+= -I${MOUNT}
.PATH:	${MOUNT}

# struct unixfs_args and MOUNT_UNIXFS are in the source tree's sys/mount.h
# (registration.diff) before they are in /usr/include: that one header is
# taken from the tree, the rest from the system.
CFLAGS+= -I${.OBJDIR}/inc
CLEANFILES+= inc/sys/mount.h
mount_unixfs.o: inc/sys/mount.h
inc/sys/mount.h: ${.CURDIR}/../../sys/sys/mount.h
	mkdir -p inc/sys
	cp ${.CURDIR}/../../sys/sys/mount.h $@

.include <bsd.prog.mk>
