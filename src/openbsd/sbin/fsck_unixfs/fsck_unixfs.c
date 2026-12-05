/* fsck_unixfs - check an early UNIX file system, as fsck(8) runs it.
 *
 * The program is filsys's fsck (fsck_filsys in fsck.filsys.c): fsck(8)
 * gives it -p, -n, -y or -f and the raw device, and it finds the edition
 * on the disk itself.  Only its exit status is fsck(8)'s: 0 for a file
 * system that is clean or whose problems were all repaired (fsck_filsys's
 * 0 and 3), 8 for anything left for a person
 * (problems it would not fix, a usage error, a disk it cannot read), as
 * /etc/rc expects of fsck -p.
 *
 * SPDX-License-Identifier: ISC */
#include "filsys_ops.h"

int
main(int argc, char **argv)
{
	int rc = fsck_filsys("fsck_unixfs", argc, argv);

	return rc == 0 || rc == 3 ? 0 : 8;
}
