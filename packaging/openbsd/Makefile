COMMENT =	early UNIX file systems: mount, check, make and label

V =		4.4.2
DISTNAME =	filsys-${V}
CATEGORIES =	sysutils
HOMEPAGE =	https://github.com/moebiusV/filsys
SITES =		https://github.com/moebiusV/filsys/releases/download/v${V}/

MAINTAINER =	David Walther <david@clearbrookdistillery.com>

# ISC
PERMIT_PACKAGE =	Yes

WANTLIB +=	c fuse

# the FUSE 2 library of the base system; mounting needs root
CONFIGURE_STYLE =	gnu
CONFIGURE_ARGS =	--with-fuse=fuse2
USE_GMAKE =		Yes

.include <bsd.port.mk>
