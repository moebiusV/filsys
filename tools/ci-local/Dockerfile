# SPDX-License-Identifier: ISC
# The packages .github/workflows/linux.yml installs, for running its jobs on a
# local machine (tools/ci-local/run.sh).  Keep the two in step.
FROM ubuntu:latest
RUN apt-get update && apt-get install -y --no-install-recommends \
    gcc make libc6-dev pkg-config libfuse3-dev skalibs-dev fuse3 makefs clang libclang-rt-dev \
    autoconf automake git curl ca-certificates util-linux mount \
    gcc-s390x-linux-gnu gcc-m68k-linux-gnu gcc-arm-linux-gnueabihf \
    libc6-dev-s390x-cross libc6-dev-m68k-cross libc6-dev-armhf-cross \
    qemu-user-binfmt gdb-multiarch
