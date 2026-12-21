/* mount_unixfs - mount an early UNIX file system with the unixfs driver.
 *
 *     mount_unixfs [-o options] [-v edition] special node
 *
 * The edition is named as mount.filsys names it: by -v, or by the option
 * version= (so that mount(8) and fstab(5) can give it).  The kernel resolves
 * the name.  As mount.filsys and the other mount helpers, it mounts
 * read-write unless -o rdonly (mount -r) asks otherwise.  An update
 * (-o update) changes no file system and needs no edition.
 *
 * There is no pledge(2) here, as in the base system's mount helpers: no
 * promise allows mount(2).
 *
 * SPDX-License-Identifier: ISC */
#include <sys/types.h>
#include <sys/mount.h>

#include <err.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "mntopts.h"

static const struct mntopt opts[] = {
	MOPT_STDOPTS,
	MOPT_UPDATE,
	{ "version", 0, MFLAG_STRVAL },
	{ NULL, 0, 0 },
};

static __dead void
usage(void)
{
	extern char *__progname;

	fprintf(stderr, "usage: %s [-o options] [-v edition] special node\n",
	    __progname);
	exit(1);
}

int
main(int argc, char **argv)
{
	struct unixfs_args args;
	union mntval val;
	char node[PATH_MAX];
	char *edition = NULL, *optp, *list;
	int ch, flags = 0;

	while ((ch = getopt(argc, argv, "o:v:")) != -1)
		switch (ch) {
		case 'o':
			if ((list = strdup(optarg)) == NULL)
				err(1, NULL);
			optp = list;
			while (optp != NULL) {
				/* getmntopt leaves val alone at the end. */
				memset(&val, 0, sizeof(val));
				getmntopt(&optp, &val, opts, &flags);
				/* Only version= carries a string. */
				if (val.strval != NULL &&
				    (edition = strdup(val.strval)) == NULL)
					err(1, NULL);
			}
			/* edition was copied out of list before this. */
			free(list);
			break;
		case 'v':
			edition = optarg;
			break;
		default:
			usage();
		}
	argc -= optind;
	argv += optind;
	if (argc != 2)
		usage();
	if (edition == NULL && (flags & MNT_UPDATE) == 0)
		edition = "unix";	/* the kernel looks at the disk */

	if (realpath(argv[1], node) == NULL)
		err(1, "realpath %s", argv[1]);
	args.fspec = argv[0];
	args.edition = edition;
	if (mount(MOUNT_UNIXFS, node, flags, &args) == -1) {
		if (errno == EINVAL && edition != NULL)
			errx(1, "%s on %s: not a %s file system, or an edition "
			    "this kernel does not mount", argv[0], node, edition);
		err(1, "%s on %s", argv[0], node);
	}
	return 0;
}
