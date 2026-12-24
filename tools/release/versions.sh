#!/bin/sh
# versions.sh VERSION: does every packaging recipe name VERSION?  Prints each
# that does not and exits 1.
# SPDX-License-Identifier: ISC
set -eu
[ $# -eq 1 ] || { echo "usage: versions.sh VERSION" >&2; exit 2; }
cd "$(dirname "$0")/../../packaging"
bad=0
is() { [ "$2" = "$3" ] || { echo "packaging/$1 says $2, not $3"; bad=1; }; }
is filsys.spec "$(sed -n 's/^Version: *//p' filsys.spec)" "$1"
is alpine/APKBUILD "$(sed -n 's/^pkgver=//p' alpine/APKBUILD)" "$1"
is PKGBUILD "$(sed -n 's/^pkgver=//p' PKGBUILD)" "$1"
is debian/changelog "$(sed -n '1s/^filsys (\([^-)]*\).*/\1/p' debian/changelog)" "$1"
is freebsd/Makefile "$(sed -n 's/^PORTVERSION=[[:space:]]*//p' freebsd/Makefile)" "$1"
is ghostbsd/Makefile "$(sed -n 's/^PORTVERSION=[[:space:]]*//p' ghostbsd/Makefile)" "$1"
is netbsd/Makefile "$(sed -n 's/^DISTNAME=[[:space:]]*filsys-//p' netbsd/Makefile)" "$1"
is openbsd/Makefile "$(sed -n 's/^V =[[:space:]]*//p' openbsd/Makefile)" "$1"
exit $bad
