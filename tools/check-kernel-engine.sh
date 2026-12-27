#! /bin/sh
# check-kernel-engine.sh -- compile the engine (MANIFEST.kernel) as the OpenBSD
# amd64 kernel compiles its own files: freestanding, no libc headers (-nostdinc),
# _KERNEL, every warning an error, and no stack frame over 512 bytes.  A libc
# call or a large stack buffer creeping back into the engine fails here.
#
#     tools/check-kernel-engine.sh SYS [CC]
#
# SYS is an OpenBSD source tree's sys directory (it needs sys/sys,
# sys/lib/libkern, sys/uvm and sys/arch/amd64/include); CC defaults to clang,
# which is given an OpenBSD target when the host is not OpenBSD.  The flags are
# those of sys/arch/amd64/conf/Makefile.amd64.  Nothing is linked.
set -e
top=$(cd "$(dirname "$0")/.." && pwd)
sys=${1:?usage: check-kernel-engine.sh SYS [CC]}
sys=$(cd "$sys" && pwd)
cc=${2:-clang}
target=
[ "$(uname -s)" = OpenBSD ] || target=--target=x86_64-unknown-openbsd

mkdir -p "${TMPDIR:-$top/tmp}"
work=$(mktemp -d "${TMPDIR:-$top/tmp}/kengine.XXXXXX")
trap 'rm -rf "$work"' EXIT INT TERM
# The kernel's object directory holds these links; <machine/...> goes through them.
ln -s "$sys/arch/amd64/include" "$work/machine"
ln -s "$sys/arch/amd64/include" "$work/amd64"

flags="$target -nostdinc -I$sys -I$work -I$sys/arch -D_KERNEL
 -O2 -Werror -Wall -Wimplicit-function-declaration -Wno-pointer-sign
 -Wframe-larger-than=512
 -Wno-address-of-packed-member -Wno-constant-conversion
 -Wno-unused-but-set-variable -Wno-gnu-folding-constant
 -mcmodel=kernel -mno-red-zone -mno-sse2 -mno-sse -mno-3dnow -mno-mmx
 -msoft-float -fno-omit-frame-pointer -ffreestanding -fno-pie"

failed=0
# an object file is named for its source: one of libkern's names would win
for f in $(grep -v '^#' "$top/MANIFEST.kernel" | grep '\.c$'); do
    if [ -e "$sys/lib/libkern/$f" ]; then
        echo "FAIL  $f: sys/lib/libkern has a $f of its own"
        failed=1
    fi
done
for f in $(grep -v '^#' "$top/MANIFEST.kernel" | grep '\.c$'); do
    if $cc $flags -c "$top/$f" -o "$work/${f%.c}.o" 2>"$work/err"; then
        echo "ok    $f"
    else
        echo "FAIL  $f"
        sed 's/^/      /' "$work/err"
        failed=1
    fi
done
exit $failed
