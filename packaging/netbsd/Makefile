DISTNAME=	filsys-4.2.0
CATEGORIES=	sysutils
MASTER_SITES=	https://github.com/moebiusV/filsys/releases/download/v4.2.0/
EXTRACT_SUFX=	.tar.gz

MAINTAINER=	david@clearbrookdistillery.com
HOMEPAGE=	https://github.com/moebiusV/filsys
COMMENT=	FUSE driver for Research Unix (PDP-7 through V10, 32V, Coherent, Xenix, 2.9/2.11BSD, System III/V) filesystem images
LICENSE=	isc

GNU_CONFIGURE=	yes
USE_TOOLS+=	gmake pkg-config
PKGCONFIG_OVERRIDE+=	filsys.pc.in

# recommended (optional): ../../devel/v7unix-toolchain, ../../emulators/prebsd
.include "../../mk/fuse.buildlink3.mk"
.include "../../mk/bsd.pkg.mk"
