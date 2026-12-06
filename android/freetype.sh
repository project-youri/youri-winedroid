#!/bin/sh
# Build FreeType as libfreetype.so (unversioned soname, required for APK jniLibs).
#   ABI=arm64-v8a|x86_64  NDK=<ndk llvm bin>  SRC=<freetype source>  PREFIX=<install dir>
set -e
: "${ABI:?}" "${NDK:?}" "${SRC:?}" "${PREFIX:?}"
case "$ABI" in arm64-v8a) T=aarch64;; x86_64) T=x86_64;; *) exit 1;; esac
cmake -S "$SRC" -B "$PREFIX/build" -G Ninja -DCMAKE_SYSTEM_NAME=Linux -DCMAKE_PLATFORM_NO_VERSIONED_SONAME=ON \
  -DCMAKE_C_COMPILER="$NDK/$T-linux-android30-clang" -DCMAKE_AR="$NDK/llvm-ar" -DCMAKE_RANLIB="$NDK/llvm-ranlib" \
  -DCMAKE_BUILD_TYPE=Release -DBUILD_SHARED_LIBS=ON -DCMAKE_INSTALL_PREFIX="$PREFIX" \
  -DFT_DISABLE_BZIP2=ON -DFT_DISABLE_PNG=ON -DFT_DISABLE_BROTLI=ON -DFT_DISABLE_HARFBUZZ=ON -DFT_DISABLE_ZLIB=ON \
  -DCMAKE_SHARED_LINKER_FLAGS=-Wl,-z,max-page-size=16384
ninja -C "$PREFIX/build" install
