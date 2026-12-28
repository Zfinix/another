#!/bin/sh
# Builds another-ps5, the PS5 helper, into ps5/build.
# Needs: brew install cmake ninja pkg-config protobuf openssl@3 opus json-c miniupnpc libevent
# ARCH=x86_64 builds the one for Intel Macs on an Apple chip, into ps5/build/another-ps5-x86_64.
set -eu

COMMIT=f30da0aaeb96fc0026cc03683153f682352e7d7c
cd "$(dirname "$0")"
BUILD="$PWD/build"
SRC="${CHIAKI_SRC:-$BUILD/chiaki-ng}"
BREW="$(brew --prefix)"
OPENSSL="$(brew --prefix openssl@3)"
ARCH="${ARCH:-$(uname -m)}"
OUT="$BUILD"
HELPER="$BUILD/another-ps5"
mkdir -p "$BUILD"

if [ "$ARCH" != "$(uname -m)" ]; then
  OUT="$BUILD/$ARCH"
  HELPER="$BUILD/another-ps5-$ARCH"
  BREW="$OUT/libs"
  OPENSSL="$BREW"
  sh intel-libs.sh "$BREW"
  export PKG_CONFIG_LIBDIR="$BREW/lib/pkgconfig"
fi

if [ ! -d "$SRC" ]; then
  git init -q "$SRC"
  git -C "$SRC" fetch -q --depth 1 https://github.com/chiaki-ng/chiaki-ng.git "$COMMIT"
  git -C "$SRC" checkout -q FETCH_HEAD
  git -C "$SRC" submodule update -q --init --depth 1 third-party/curl third-party/gf-complete third-party/jerasure third-party/nanopb
fi

if ! git -C "$SRC" apply --reverse --check "$PWD/chiaki.patch" 2>/dev/null; then
  git -C "$SRC" apply "$PWD/chiaki.patch"
fi

if [ ! -x "$BUILD/venv/bin/python3" ]; then
  python3 -m venv "$BUILD/venv"
  "$BUILD/venv/bin/pip" -q install protobuf setuptools
fi
PATH="$BUILD/venv/bin:$PATH"

# Homebrew's shared include folder can hold another OpenSSL, so the pinned one is searched first.
mkdir -p "$OUT/include"
ln -sfn "$OPENSSL/include/openssl" "$OUT/include/openssl"
echo "include_directories(BEFORE \"$OUT/include\")" > "$OUT/openssl.cmake"
cmake -S "$SRC" -B "$OUT/chiaki" -G Ninja -Wno-dev \
  -DCMAKE_BUILD_TYPE=Release -DCMAKE_OSX_ARCHITECTURES="$ARCH" -DBUILD_SHARED_LIBS=OFF -DCMAKE_POLICY_VERSION_MINIMUM=3.5 \
  -DCHIAKI_ENABLE_TESTS=OFF -DCHIAKI_ENABLE_CLI=OFF -DCHIAKI_ENABLE_GUI=OFF -DCHIAKI_ENABLE_SETSU=OFF \
  -DCHIAKI_ENABLE_STEAMDECK_NATIVE=OFF -DCHIAKI_ENABLE_STEAM_SHORTCUT=OFF -DCHIAKI_ENABLE_FFMPEG_DECODER=OFF \
  -DCHIAKI_ENABLE_PI_DECODER=OFF -DCHIAKI_ENABLE_SPEEX=OFF \
  -DUSE_NGHTTP2=OFF -DCURL_USE_LIBSSH2=OFF -DUSE_LIBIDN2=OFF -DCURL_USE_LIBPSL=OFF -DCURL_BROTLI=OFF -DCURL_ZSTD=OFF -DCURL_DISABLE_LDAP=ON \
  -DOPENSSL_ROOT_DIR="$OPENSSL" -DCMAKE_PROJECT_INCLUDE="$OUT/openssl.cmake" -DCMAKE_PREFIX_PATH="$OPENSSL;$BREW" \
  -DPYTHON_EXECUTABLE="$BUILD/venv/bin/python3" > "$OUT/configure.log" 2>&1 || { tail -30 "$OUT/configure.log"; exit 1; }
ninja -C "$OUT/chiaki" chiaki-lib > "$OUT/build.log" 2>&1 || { tail -30 "$OUT/build.log"; exit 1; }

LIB="$OUT/chiaki"
xcrun --sdk macosx clang -arch "$ARCH" -O2 -fobjc-arc -Wall -mmacosx-version-min=13.0 -o "$HELPER" src/main.m \
  -I"$SRC/lib/include" -I"$LIB/lib/include" -I"$SRC/third-party/curl/include" -I"$OPENSSL/include" -I"$BREW/include" \
  "$LIB/lib/libchiaki.a" "$LIB/third-party/curl/lib/libcurl.a" "$LIB/third-party/libjerasure.a" "$LIB/third-party/libgf_complete.a" \
  "$LIB/third-party/nanopb/libprotobuf-nanopb.a" \
  "$BREW/lib/libopus.a" "$BREW/lib/libjson-c.a" "$BREW/lib/libminiupnpc.a" "$BREW/lib/libevent.a" \
  "$OPENSSL/lib/libssl.a" "$OPENSSL/lib/libcrypto.a" -lz \
  -framework AppKit -framework AVFoundation -framework AudioToolbox -framework CoreAudio -framework CoreServices -framework Foundation \
  -framework GameController -framework IOKit -framework Security -framework SystemConfiguration -framework CoreFoundation \
  -framework CoreHaptics -framework CoreMedia -framework CoreVideo -framework VideoToolbox -Wl,-w
echo "$HELPER"
