#!/bin/sh
# Turn a GameNative proton-wine checkout into the Winedroid source tree.
#   apply.sh <wine-src>
set -e
SRC=$(cd "${1:?usage: apply.sh <wine-src>}" && pwd)
HERE=$(cd "$(dirname "$0")" && pwd)
cd "$SRC"
# 1. drop everything Android/Bionic cannot use (X11, Pulse, ALSA, Wayland, mac, Steam client, old Android driver)
while read -r d; do [ -n "$d" ] && rm -rf "$d"; done < "$HERE/delete-dirs.txt"
while read -r f; do [ -n "$f" ] && rm -f "$f"; done < "$HERE/delete-files.txt"
# 2. patches to files that stay
for p in "$HERE"/patches/*.patch; do
  [ -s "$p" ] || continue
  # already contained upstream (they fixed it themselves): nothing to do
  if git apply --reverse --check --whitespace=nowarn "$p" 2>/dev/null; then echo "already upstream: $p"; continue; fi
  git apply --3way --whitespace=nowarn "$p" 2>/dev/null || git apply --whitespace=nowarn "$p" || { echo "patch failed: $p" >&2; exit 1; }
done
# 3. files that are entirely ours (Android drivers, gamepad bus, build scripts)
cp -a "$HERE/overlay/." .
mkdir -p android && cp -a "$HERE/android/." android/
# 4. regenerate what depends on the above
autoconf; autoheader
if [ -f dlls/winevulkan/vk.xml ]; then (cd dlls/winevulkan && python3 ./make_vulkan -x "$PWD/vk.xml" -X "$PWD/video.xml"); fi
tools/make_requests >/dev/null 2>&1 || true
