#!/bin/sh
# Install a finished Wine build and pack it: stripped, without import libs/headers/man pages.
# Wine ONLY. FEX, Zink and DXVK are separate repositories with their own releases (youri-FEX, youri-zink, yuri-dxvk);
# the host app installs them next to Wine.
#   ABI=arm64-v8a|x86_64  BUILD=<wine build dir>  MINGW=<llvm-mingw bin>  OUT=<dir>  [FT=<freetype prefix>]
set -e
: "${ABI:?}" "${BUILD:?}" "${MINGW:?}" "${OUT:?}"
# make install may still build PE files: needs the cross compilers on PATH
export PATH="$MINGW${NDK:+:$NDK}:$PATH"
STAGE=$(mktemp -d)
make -C "$BUILD" install DESTDIR="$STAGE" -j"$(nproc)" >/dev/null
R="$OUT/winedroid-$ABI"; rm -rf "$R"; mkdir -p "$R"
( cd "$STAGE/usr/local" && tar cf - --exclude='*.a' --exclude=include --exclude=man --exclude='*.exe16' --exclude='*.dll16' --exclude='*.drv16' --exclude='*.mod16' --exclude='*.vxd' "$ABI" share/wine ) | tar xf - -C "$R"
# the loader is exec'd for every new Windows process, so it must be in the package
mkdir -p "$R/$ABI/bin"
for f in wine wine-preloader; do [ -f "$BUILD/loader/$f" ] && [ ! -e "$R/$ABI/bin/$f" -o -L "$R/$ABI/bin/$f" ] && cp "$BUILD/loader/$f" "$R/$ABI/bin/$f"; done
chmod +x "$R/$ABI/bin/"* 2>/dev/null || true
L="$R/$ABI/lib/wine"
if [ "$ABI" = arm64-v8a ]; then U="$L/aarch64-unix"; W="$L/aarch64-windows"; else U="$L/x86_64-unix"; W="$L/x86_64-windows"; fi
find "$R" -type f \( -name '*.dll' -o -name '*.exe' -o -name '*.drv' -o -name '*.sys' -o -name '*.so' -o -name '*.ocx' -o -name '*.cpl' -o -name '*.acm' \) \
  | xargs -P8 -n20 "$MINGW/llvm-strip" --strip-debug 2>/dev/null || true
[ -n "$FT" ] && cp "$FT/lib/libfreetype.so" "$U/"
# licence of the statically linked ntsync library
[ -f "$BUILD/deps/ntsync-android.LICENSE" ] && cp "$BUILD/deps/ntsync-android.LICENSE" "$R/"
( cd "$OUT" && tar cf - "winedroid-$ABI" | xz -T0 -6 > "winedroid-$ABI.tar.xz" )
rm -rf "$STAGE"
echo "$OUT/winedroid-$ABI.tar.xz"
