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
# ccache "masquerade": symlinks named like the compilers, first in PATH, so every compile (unix side
# with the NDK clang AND the PE side with llvm-mingw) is cached without touching configure.
if command -v ccache >/dev/null 2>&1; then
  CCBIN=$(mktemp -d); CCACHE=$(command -v ccache)
  for n in ${TRIPLE}${API}-clang ${TRIPLE}${API}-clang++ \
           aarch64-w64-mingw32-clang arm64ec-w64-mingw32-clang i686-w64-mingw32-clang x86_64-w64-mingw32-clang \
           aarch64-w64-mingw32-gcc arm64ec-w64-mingw32-gcc i686-w64-mingw32-gcc x86_64-w64-mingw32-gcc; do
    command -v "$n" >/dev/null 2>&1 && ln -s "$CCACHE" "$CCBIN/$n"
  done
  export PATH="$CCBIN:$PATH"; echo "ccache enabled: $(ls "$CCBIN" | wc -l) compilers wrapped"
fi
# libntsync_android.a: userspace ntsync (only used when WINENTSYNC=1 is set), linked into ntdll.so and wineserver.
# NTSYNC = checkout of GameNative/ntsync-android (Rust).
: "${NTSYNC:?}"
( cd "$NTSYNC" && rustup target add "$TRIPLE" && \
  env "CARGO_TARGET_$(echo "$TRIPLE" | tr 'a-z-' 'A-Z_')_LINKER=$NDK/${TRIPLE}${API}-clang" AR="$NDK/llvm-ar" \
      cargo build --release --locked --target "$TRIPLE" )
mkdir -p "$OUT/deps"
cp "$NTSYNC/target/$TRIPLE/release/libntsync_android.a" "$OUT/deps/"
cp "$NTSYNC/LICENSE" "$OUT/deps/ntsync-android.LICENSE" 2>/dev/null || cp "$SRC/android/ntsync_android/LICENSE" "$OUT/deps/ntsync-android.LICENSE"
export LDFLAGS="-L$OUT/deps $LDFLAGS"
cd "$OUT"
# FREETYPE = prefix with include/freetype2 and lib/libfreetype.so built for this ABI (see android/freetype.sh);
# Wine dlopens libfreetype.so at run time, so ship it next to the other libs.
if [ -n "$FREETYPE" ]; then
  FT=--with-freetype; export FREETYPE_CFLAGS="-I$FREETYPE/include/freetype2" FREETYPE_LIBS="-L$FREETYPE/lib -lfreetype"
else FT=--without-freetype; fi
# flex/bison are only needed to regenerate parsers; generated ones ship in the tree
[ -n "$wine_cv_recent_flex" ] || export wine_cv_recent_flex=yes
"$SRC/configure" --host=$TRIPLE --with-wine-tools="$TOOLS" $WIN --disable-tests \
  --without-x --without-wayland --without-gstreamer --enable-winegstreamer $FT --with-mingw $EXTRA \
  host_alias=$TRIPLE CC=${TRIPLE}${API}-clang CXX=${TRIPLE}${API}-clang++
make -k -j"$(nproc)" "$@"   # -k: report every error in one run
# winegstreamer's Unix side: H.264/AAC through MediaCodec, written in Rust.
( cd "$SRC/android/wg-mediacodec" && rustup target add "$TRIPLE" && \
  env "CARGO_TARGET_$(echo "$TRIPLE" | tr 'a-z-' 'A-Z_')_LINKER=$NDK/${TRIPLE}${API}-clang" AR="$NDK/llvm-ar" \
      cargo build --release --locked --target "$TRIPLE" --target-dir "$OUT/wg-mediacodec" )
mkdir -p dlls/winegstreamer
cp "$OUT/wg-mediacodec/$TRIPLE/release/libwinegstreamer.so" dlls/winegstreamer/winegstreamer.so
# wineaaudio's Unix side, on AAudio, written in Rust; it takes the Nt* calls from the ntdll.so built above.
( cd "$SRC/android/wineaaudio" && rustup target add "$TRIPLE" && \
  env "CARGO_TARGET_$(echo "$TRIPLE" | tr 'a-z-' 'A-Z_')_LINKER=$NDK/${TRIPLE}${API}-clang" AR="$NDK/llvm-ar" \
      NTDLL_DIR="$OUT/dlls/ntdll" cargo build --release --locked --target "$TRIPLE" --target-dir "$OUT/wineaaudio" )
mkdir -p dlls/wineaaudio.drv
cp "$OUT/wineaaudio/$TRIPLE/release/libwineaaudio.so" dlls/wineaaudio.drv/wineaaudio.so
[ -n "$CCBIN" ] && ccache -s || true
