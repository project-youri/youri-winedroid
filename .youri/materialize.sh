#!/bin/sh
# Check out an upstream tag (The412Banner/proton-wine, the Wine layer of DroidDeck-Bionic) and apply its
# Android patch list, the same one its build script applies, so we get the plain source tree it builds from.
#   materialize.sh <tag> <new directory>
set -e
TAG=$1; DIR=$2
REPO=${UPSTREAM_REPO:-https://github.com/The412Banner/proton-wine}
git init -q "$DIR"; cd "$DIR"
git fetch -q --depth=1 "$REPO" "refs/tags/$TAG"
git -c advice.detachedHead=false checkout -q FETCH_HEAD
LIST=$(sed -n '/PATCHES=(/,/^ *)/p' build-scripts/build-step-arm64ec.sh | sed -n 's/^[[:space:]]*"\([^"]*\)".*/\1/p')
[ -n "$LIST" ] || { echo "no patch list found" >&2; exit 1; }
N=0
# three patches upstream applies in separate steps (protocol and host tools)
LIST="server_protocol.def.patch tools_winebuild_arm64ec_x86_64_asm.patch tools_winebuild_spec32_c_import_thunks.patch $LIST"
for p in $LIST; do
  git apply --whitespace=nowarn "android/patches/$p" || { echo "patch failed: $p" >&2; exit 1; }
  N=$((N+1))
done
echo "$N patches applied"
rm -rf android/patches android/wayland-deps android/android_sysvshm android/*.py
