#!/bin/sh
# SPDX-License-Identifier: ISC
# run-guest.sh GUEST: boot one prebsd guest (one at a time), run gen-images.sh in
# it, and bring the images, manifests and verdicts back into ./out-GUEST.
# On the VM host; needs prebsd's dev/dev-images (PREBSD names its directory).
guest=${1:?usage: run-guest.sh GUEST}
prebsd=${PREBSD:-$HOME/claude/prebsd}
here=$(cd "$(dirname "$0")" && pwd)
work=${TMPDIR:-/tmp}/judge-$guest
mkdir -p "$work" && rm -f "$work"/*.img "$work"/*.manifest "$work"/*.verdict "$work"/ref-*.h || exit 1
cp "$here/gen-images.sh" "$work/gen-images.sh"
(cd "$work" && DEV_SYNC=1 "$prebsd/dev/dev-images" run "$guest" sh gen-images.sh) || exit 1
mkdir -p "out-$guest" && cp -p "$work"/*.img "$work"/*.manifest "$work"/*.verdict "$work"/ref-*.h "$work"/uname.txt "out-$guest"/ 2>/dev/null
"$prebsd/dev/dev-images" stop "$guest" >/dev/null 2>&1
