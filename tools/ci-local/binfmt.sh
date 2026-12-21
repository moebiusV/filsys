#!/bin/sh
# SPDX-License-Identifier: ISC
# binfmt.sh COMMAND...: inside the container of run.sh, register qemu-user for
# the cross targets in a private binfmt_misc (a user namespace; Linux 6.7 or
# later) and run COMMAND there.  The host kernel is left as it was.
if [ "$1" != --inside ]; then
    exec unshare --user --map-root-user --mount sh "$0" --inside "$@"
fi
shift
mount -t binfmt_misc none /proc/sys/fs/binfmt_misc || exit 1
for a in s390x m68k arm; do
    cat /usr/lib/binfmt.d/qemu-$a.conf >/proc/sys/fs/binfmt_misc/register || exit 1
done
exec "$@"
