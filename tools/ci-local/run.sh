#!/bin/sh
# SPDX-License-Identifier: ISC
# run.sh COMMAND...: run COMMAND in the CI-like container, with the source tree
# at /src and /dev/fuse for live mounts.
set -e
top=$(cd "$(dirname "$0")/../.." && pwd)
docker build -q -t filsys-ci "$top/tools/ci-local" >/dev/null
# the caller must exist in the container: fusermount3 asks who it is
exec docker run --rm -i --user "$(id -u):$(id -g)" \
    -v /etc/passwd:/etc/passwd:ro \
    --device /dev/fuse --cap-add SYS_ADMIN \
    --security-opt apparmor=unconfined --security-opt seccomp=unconfined \
    -e HOME=/tmp -e TERM=dumb -v "$top:/src" -w /src filsys-ci "$@"
