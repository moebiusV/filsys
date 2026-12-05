/* fsck_main.c - fsck.filsys's main: the program is fsck_filsys
 * (fsck.filsys.c), which OpenBSD's fsck_unixfs runs under its own main.
 * SPDX-License-Identifier: ISC */
#include "filsys_ops.h"

int main(int argc, char **argv)
{
    /* fsck.filsys's status: 1 when errors were found, repaired or not. */
    int rc = fsck_filsys("fsck.filsys", argc, argv);
    return rc == 3 ? 1 : rc;
}
