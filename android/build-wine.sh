#!/bin/sh
# Cross-build Winedroid (Wine for Android/Bionic) for one ABI.
#   ABI=arm64-v8a|x86_64   MINGW=<llvm-mingw bin>   NDK=<ndk-llvm-bin dir>   TOOLS=<host wine-tools build dir>   OUT=<build dir>
# arm64-v8a runs Windows ARM64/ARM64EC natively (x86 apps via FEX); x86_64 runs x86 apps natively.
set -e
SRC=$(cd "$(dirname "$0")/.." && pwd)
: "${ABI:?}" "${NDK:?}" "${TOOLS:?}" "${OUT:?}"
API=${API:-30}
case "$ABI" in
  arm64-v8a) TRIPLE=aarch64-linux-android
             # ARM64EC + ARM64 PE for native apps, i386 PE for the FEX WoW64 layer
             WIN='--enable-archs=arm64ec,aarch64,i386' ;;
  x86_64)    TRIPLE=x86_64-linux-android
             # NDK libunwind's unw_context_t is not a ucontext on x86_64; Wine's own DWARF unwinder is enough.
             EXTRA=--without-unwind
             WIN=--enable-win64 ;;
  *) echo "unknown ABI $ABI" >&2; exit 1 ;;
esac
# MINGW = llvm-mingw bin dir (PE cross compiler); the NDK clang crashes on some PE builds.
export PATH="${MINGW:+$MINGW:}$NDK:$PATH"
mkdir -p "$OUT" && cd "$OUT"
# FREETYPE = prefix with include/freetype2 and lib/libfreetype.so built for this ABI (see android/freetype.sh);
# Wine dlopens libfreetype.so at run time, so ship it next to the other libs.
if [ -n "$FREETYPE" ]; then
  FT=--with-freetype; export FREETYPE_CFLAGS="-I$FREETYPE/include/freetype2" FREETYPE_LIBS="-L$FREETYPE/lib -lfreetype"
else FT=--without-freetype; fi
# flex/bison are only needed to regenerate parsers; generated ones ship in the tree
[ -n "$wine_cv_recent_flex" ] || export wine_cv_recent_flex=yes
"$SRC/configure" --host=$TRIPLE --with-wine-tools="$TOOLS" $WIN --disable-tests \
  --without-x --without-wayland $FT --with-mingw $EXTRA \
  host_alias=$TRIPLE CC=${TRIPLE}${API}-clang CXX=${TRIPLE}${API}-clang++
make -j"$(nproc)" "$@"
