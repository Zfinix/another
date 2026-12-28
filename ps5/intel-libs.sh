#!/bin/sh
# Builds the libraries another-ps5 needs for Intel Macs, which Homebrew no longer has ready.
# Usage: sh ps5/intel-libs.sh <folder to install into>
set -eu

PREFIX="$1"
WORK="$PREFIX/build"
JOBS="$(sysctl -n hw.ncpu)"
[ -f "$PREFIX/.done" ] && exit
mkdir -p "$WORK"
unset CFLAGS CPPFLAGS LDFLAGS CPATH LIBRARY_PATH PKG_CONFIG_PATH
export MACOSX_DEPLOYMENT_TARGET=13.0

fetch() {
  curl -fsSL --retry 4 "$2" -o "$WORK/$1.tar.gz"
  echo "$3  $WORK/$1.tar.gz" | shasum -a 256 -c - > /dev/null
  rm -rf "${WORK:?}/$1"
  mkdir "$WORK/$1"
  tar xf "$WORK/$1.tar.gz" -C "$WORK/$1" --strip-components 1
}

with_cmake() {
  name="$1"
  shift
  {
    cmake -S "$WORK/$name" -B "$WORK/$name-build" -G Ninja -Wno-dev -DCMAKE_BUILD_TYPE=Release -DCMAKE_OSX_ARCHITECTURES=x86_64 \
      -DCMAKE_POLICY_VERSION_MINIMUM=3.5 -DBUILD_SHARED_LIBS=OFF -DCMAKE_INSTALL_PREFIX="$PREFIX" -DCMAKE_INSTALL_LIBDIR=lib "$@"
    ninja -C "$WORK/$name-build" install
  } > "$WORK/$name.log" 2>&1 || { tail -30 "$WORK/$name.log"; exit 1; }
}

fetch openssl https://github.com/openssl/openssl/releases/download/openssl-3.5.10/openssl-3.5.10.tar.gz 809c73022dfbda5dc7c6c6908cb838d59cbbace61c02f4e6b5cbf0b3c456ca03
fetch opus https://ftp.osuosl.org/pub/xiph/releases/opus/opus-1.6.1.tar.gz 6ffcb593207be92584df15b32466ed64bbec99109f007c82205f0194572411a1
fetch json-c https://s3.amazonaws.com/json-c_releases/releases/json-c-0.19.tar.gz 37ad0249902e301bd9052bf712e511fcc6acff4ecaad4b5900aad9ce564e26de
fetch miniupnpc https://github.com/miniupnp/miniupnp/releases/download/miniupnpc_2_3_5/miniupnpc-2.3.5.tar.gz b9a1e57233216c5f62572de6d628e73e910f50cdb71e9c0eb89b169ce154d256
fetch libevent https://github.com/libevent/libevent/releases/download/release-2.1.13-stable/libevent-2.1.13-stable.tar.gz f7e9383b8c0baa81b687e5b5eecc01beefaf1b19b64151d95ed61647fe7a315c

with_cmake opus
with_cmake json-c -DBUILD_TESTING=OFF -DBUILD_APPS=OFF -DDISABLE_WERROR=ON
with_cmake miniupnpc -DUPNPC_BUILD_SHARED=OFF -DUPNPC_BUILD_STATIC=ON -DUPNPC_BUILD_TESTS=OFF -DUPNPC_BUILD_SAMPLE=OFF
with_cmake libevent -DEVENT__LIBRARY_TYPE=STATIC -DEVENT__DISABLE_OPENSSL=ON -DEVENT__DISABLE_MBEDTLS=ON -DEVENT__DISABLE_TESTS=ON -DEVENT__DISABLE_SAMPLES=ON -DEVENT__DISABLE_BENCHMARK=ON
(
  cd "$WORK/openssl"
  ./Configure darwin64-x86_64-cc no-shared no-tests no-docs no-apps --prefix="$PREFIX" --openssldir=/private/etc/ssl --libdir=lib
  make -j"$JOBS"
  make install_dev
) > "$WORK/openssl.log" 2>&1 || { tail -30 "$WORK/openssl.log"; exit 1; }
rm -rf "$WORK"
touch "$PREFIX/.done"
