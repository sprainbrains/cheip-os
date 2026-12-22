#!/bin/sh
# Build the Fplus T800 kernel and device packages with pmbootstrap.
# Called by the release device matrix with <aports-dir> <repo-dir>; can also
# be run by hand after `pmbootstrap init` (device fplus-t800).
set -eu
D=$(dirname "$(readlink -f "$0")")
REPO=$(cd "$D/../.." && pwd)
APORTS=${1:-$(pmbootstrap config aports)}
DEV=fplus-t800

sh "$D/build/prepare-aports.sh" "$APORTS" "$REPO"
pmbootstrap config device "$DEV"
pmbootstrap checksum linux-fplus-t800 device-fplus-t800
pmbootstrap -y build --arch aarch64 linux-fplus-t800 device-fplus-t800
