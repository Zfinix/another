#!/bin/bash
# Builds another-ps5 for Linux or Windows into ps5/build, as one file that needs only the system.
#
# Linux: apt install build-essential cmake ninja-build pkg-config nasm protobuf-compiler python3-venv libssl-dev libopus-dev
#   libjson-c-dev libminiupnpc-dev libevent-dev zlib1g-dev libva-dev libasound2-dev libpulse-dev libudev-dev
# Windows: MSYS2's CLANG64 shell with diffutils git make nasm tar, and clang cmake ninja pkgconf protobuf python
#   openssl opus json-c miniupnpc libevent zlib from its own packages.
# From another system, set CROSS to the compiler's prefix and SYSROOT to a folder with those packages.
set -euo pipefail

CHIAKI_COMMIT=f30da0aaeb96fc0026cc03683153f682352e7d7c
X264_COMMIT=b35605ace3ddf7c1a5d67a2eb553f034aef41d55
NV_COMMIT=f2053071ea93137255b6dcf42e9b4c9e0965a44e
AMF_COMMIT=57ee0cfb0e1a08d9041f77435653794c1b012be0
IMPLIB_COMMIT=a3e167cf978a5b8a38ec0f710d8c4331e8dcdd9a
FFMPEG=9.1
FFMPEG_SHA=1a4d394ae63d190a526cd052eb4415c156b5c5e2df37efab41a7de0b8fde2433
SDL=3.4.22
SDL_SHA=60311d7eb782ba4db8dcf29c01c25e04071973a464a31dd96016dcdbe3ec9427

cd "$(dirname "$0")/.."
PS5="$PWD"
CROSS="${CROSS:-}"
case "$(uname -s)$CROSS" in
  *mingw*|MINGW*|MSYS*|CLANG*) SYSTEM=windows ;;
  Linux) SYSTEM=linux ;;
  *) echo "Use ps5/build.sh on a Mac, or set CROSS to build for Windows" >&2; exit 1 ;;
esac
BUILD="$PS5/build/$SYSTEM"
SOURCES="${SOURCES:-$PS5/build/sources}"
JOBS="${JOBS:-$(getconf _NPROCESSORS_ONLN 2>/dev/null || nproc)}"
mkdir -p "$BUILD" "$SOURCES"

# Runs a step quietly, and shows the end of its log when it fails.
step() {
  local name="$1"
  shift
  echo "$name"
  "$@" > "$BUILD/$name.log" 2>&1 || { tail -40 "$BUILD/$name.log"; exit 1; }
}

# Tries a download a few times, as one dropped connection should not end a long build.
retry() {
  for _ in 1 2 3 4; do
    "$@" && return
    sleep 3
  done
  "$@"
}

fetch_commit() {
  local folder="$SOURCES/$1"
  [ -f "$folder/.fetched" ] && return
  rm -rf "$folder"
  git init -q "$folder"
  git -C "$folder" config core.autocrlf false
  retry git -C "$folder" fetch -q --depth 1 "$2" "$3"
  git -C "$folder" checkout -q FETCH_HEAD
  if [ $# -gt 3 ]; then
    retry git -C "$folder" submodule update -q --init --depth 1 "${@:4}"
  fi
  touch "$folder/.fetched"
}

fetch_archive() {
  local folder="$SOURCES/$1" archive="$SOURCES/${2##*/}"
  [ -f "$folder/.fetched" ] && return
  retry curl -fsSL "$2" -o "$archive"
  echo "$3  $archive" | { sha256sum -c - 2>/dev/null || shasum -a 256 -c -; } > /dev/null
  rm -rf "$folder"
  mkdir -p "$folder"
  tar xf "$archive" -C "$folder" --strip-components 1
  rm "$archive"
  touch "$folder/.fetched"
}

fetch_commit chiaki https://github.com/chiaki-ng/chiaki-ng.git $CHIAKI_COMMIT third-party/curl third-party/gf-complete third-party/jerasure third-party/nanopb
fetch_commit x264 https://code.videolan.org/videolan/x264.git $X264_COMMIT
fetch_commit nv https://github.com/FFmpeg/nv-codec-headers.git $NV_COMMIT
fetch_commit amf https://github.com/GPUOpen-LibrariesAndSDKs/AMF.git $AMF_COMMIT
fetch_archive ffmpeg "https://ffmpeg.org/releases/ffmpeg-$FFMPEG.tar.xz" $FFMPEG_SHA
fetch_archive sdl "https://github.com/libsdl-org/SDL/releases/download/release-$SDL/SDL3-$SDL.tar.gz" $SDL_SHA
if [ $SYSTEM = linux ]; then
  fetch_commit implib https://github.com/yugr/Implib.so.git $IMPLIB_COMMIT
fi

CHIAKI="$SOURCES/chiaki"
if ! git -C "$CHIAKI" apply --reverse --check "$PS5/chiaki.patch" 2>/dev/null; then
  git -C "$CHIAKI" apply "$PS5/chiaki.patch"
fi

if [ ! -d "$BUILD/venv" ]; then
  python3 -m venv "$BUILD/venv"
  # The protoc in older Linux systems is too old for the engine, and this brings its own.
  "$BUILD/venv/bin/pip" -q install protobuf setuptools $([ $SYSTEM = linux ] && echo grpcio-tools)
fi
PATH="$BUILD/venv/bin:$PATH"

# The app's flags for its own code must not reach the libraries, nor another package manager's folders.
unset CFLAGS CPPFLAGS LDFLAGS CPATH LIBRARY_PATH PKG_CONFIG_PATH
CMAKE_OPTIONS=(-G Ninja -Wno-dev -DCMAKE_BUILD_TYPE=Release -DBUILD_SHARED_LIBS=OFF -DCMAKE_POLICY_VERSION_MINIMUM=3.5)
X264_OPTIONS=()
FFMPEG_OPTIONS=()
SDL_OPTIONS=(-DSDL_CAMERA=OFF)
CHIAKI_OPTIONS=()
CC=gcc
STRIP=strip
if [ $SYSTEM = windows ]; then
  CC="${CROSS}clang"
  STRIP="${CROSS}strip"
  export CC
  SYSROOT="${SYSROOT:-${MINGW_PREFIX:-}}"
  X264_OPTIONS=(--host=x86_64-w64-mingw32 ${CROSS:+--cross-prefix=$CROSS})
  FFMPEG_OPTIONS=(--arch=x86_64 --target-os=mingw64 --cc="$CC" --cxx="${CROSS}clang++" ${CROSS:+--enable-cross-compile --cross-prefix=$CROSS}
    --enable-w32threads --enable-mediafoundation --enable-d3d11va --enable-amf --enable-encoder=h264_mf,h264_amf
    --enable-hwaccel=h264_d3d11va,hevc_d3d11va,h264_d3d11va2,hevc_d3d11va2)
  CHIAKI_OPTIONS=(-DCURL_USE_SCHANNEL=ON -DCURL_USE_OPENSSL=OFF -DOPENSSL_USE_STATIC_LIBS=ON -DOPENSSL_ROOT_DIR="$SYSROOT" -DCMAKE_C_FLAGS=-DMINIUPNP_STATICLIB)
  if [ -n "$CROSS" ]; then
    cat > "$BUILD/toolchain.cmake" <<END
set(CMAKE_SYSTEM_NAME Windows)
set(CMAKE_SYSTEM_PROCESSOR x86_64)
set(CMAKE_C_COMPILER ${CROSS}clang)
set(CMAKE_CXX_COMPILER ${CROSS}clang++)
set(CMAKE_RC_COMPILER ${CROSS}windres)
set(CMAKE_FIND_ROOT_PATH "$SYSROOT")
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)
END
    CMAKE_OPTIONS+=(-DCMAKE_TOOLCHAIN_FILE="$BUILD/toolchain.cmake")
    export PKG_CONFIG_LIBDIR="$SYSROOT/lib/pkgconfig" PKG_CONFIG_SYSROOT_DIR="$(dirname "$SYSROOT")"
  fi
else
  X264_OPTIONS=(--enable-pic)
  FFMPEG_OPTIONS=(--enable-pthreads --enable-vaapi --enable-encoder=h264_vaapi --enable-hwaccel=h264_vaapi,hevc_vaapi)
  SDL_OPTIONS+=(-DSDL_VIDEO=OFF -DSDL_UNIX_CONSOLE_BUILD=ON)
  CHIAKI_OPTIONS=(-DCURL_CA_FALLBACK=ON -DCURL_CA_BUNDLE=none -DCURL_CA_PATH=none)
fi

LIBS="$BUILD/libs"
mkdir -p "$LIBS" "$BUILD/x264" "$BUILD/ffmpeg"

if [ ! -f "$LIBS/lib/libSDL3.a" ]; then
  step sdl-configure cmake -S "$SOURCES/sdl" -B "$BUILD/sdl" "${CMAKE_OPTIONS[@]}" -DSDL_SHARED=OFF -DSDL_STATIC=ON -DSDL_TEST_LIBRARY=OFF \
    -DSDL_RENDER=OFF -DSDL_GPU=OFF -DCMAKE_INSTALL_LIBDIR=lib -DCMAKE_INSTALL_PREFIX="$LIBS" "${SDL_OPTIONS[@]}"
  step sdl ninja -C "$BUILD/sdl" install
fi

if [ ! -f "$LIBS/lib/libx264.a" ]; then
  cd "$BUILD/x264"
  step x264-configure "$SOURCES/x264/configure" --prefix="$LIBS" --enable-static --disable-cli --disable-opencl --bit-depth=8 --chroma-format=420 "${X264_OPTIONS[@]}"
  step x264 make -j"$JOBS" install
fi

if [ ! -f "$LIBS/lib/libavformat.a" ]; then
  mkdir -p "$LIBS/include/AMF"
  cp -R "$SOURCES/amf/amf/public/include/"* "$LIBS/include/AMF/"
  cp -R "$SOURCES/nv/include/ffnvcodec" "$LIBS/include/"
  # FFmpeg asks pkg-config about two libraries that are in one known place, so it is told here.
  cat > "$BUILD/pkg-config" <<END
#!/bin/sh
case "\$*" in
  *--version*) echo 0.29 ;;
  *--exists*libva*|*--exists*x264*|*--exists*ffnvcodec*) ;;
  *--exists*) exit 1 ;;
  *--cflags*) echo "-I$LIBS/include" ;;
  *--libs*x264*) echo "-L$LIBS/lib -lx264 -lpthread -lm" ;;
  *--libs*libva-drm*) echo "-lva-drm -lva" ;;
  *--libs*libva*) echo "-lva" ;;
esac
END
  chmod +x "$BUILD/pkg-config"
  cd "$BUILD/ffmpeg"
  step ffmpeg-configure "$SOURCES/ffmpeg/configure" --prefix="$LIBS" --pkg-config="$BUILD/pkg-config" --extra-cflags="-I$LIBS/include" --extra-ldflags="-L$LIBS/lib" \
    --disable-everything --disable-autodetect --disable-programs --disable-doc --disable-network --disable-avdevice --disable-avfilter \
    --enable-gpl --enable-version3 --enable-libx264 --enable-ffnvcodec --enable-nvenc --enable-swscale --enable-swresample \
    --enable-decoder=h264,hevc --enable-encoder=libx264,aac,h264_nvenc --enable-muxer=mp4 --enable-protocol=file "${FFMPEG_OPTIONS[@]}"
  step ffmpeg make -j"$JOBS" install
fi

cd "$PS5"
# The engine patches curl with git apply, which skips every file without a word when it finds this repository around it.
step chiaki-configure env GIT_DIR=none cmake -S "$CHIAKI" -B "$BUILD/chiaki" "${CMAKE_OPTIONS[@]}" \
  -DCHIAKI_ENABLE_TESTS=OFF -DCHIAKI_ENABLE_CLI=OFF -DCHIAKI_ENABLE_GUI=OFF -DCHIAKI_ENABLE_SETSU=OFF \
  -DCHIAKI_ENABLE_STEAMDECK_NATIVE=OFF -DCHIAKI_ENABLE_STEAM_SHORTCUT=OFF -DCHIAKI_ENABLE_FFMPEG_DECODER=OFF \
  -DCHIAKI_ENABLE_PI_DECODER=OFF -DCHIAKI_ENABLE_SPEEX=OFF -DCHIAKI_USE_SYSTEM_JERASURE=OFF -DCHIAKI_USE_SYSTEM_NANOPB=OFF \
  -DUSE_NGHTTP2=OFF -DCURL_USE_LIBSSH2=OFF -DUSE_LIBIDN2=OFF -DCURL_USE_LIBPSL=OFF -DCURL_BROTLI=OFF -DCURL_ZSTD=OFF -DCURL_DISABLE_LDAP=ON \
  -DPYTHON_EXECUTABLE="$BUILD/venv/bin/python3" "${CHIAKI_OPTIONS[@]}"
step chiaki ninja -C "$BUILD/chiaki" chiaki-lib

ENGINE="$BUILD/chiaki"
FLAGS=(-std=gnu11 -O2 -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers -DCURL_STATICLIB
  -I"$CHIAKI/lib/include" -I"$ENGINE/lib/include" -I"$CHIAKI/third-party/curl/include" -I"$LIBS/include")
ARCHIVES=("$ENGINE/lib/libchiaki.a" "$ENGINE/third-party/curl/lib/libcurl.a" "$ENGINE/third-party/libjerasure.a"
  "$ENGINE/third-party/libgf_complete.a" "$ENGINE/third-party/nanopb/libprotobuf-nanopb.a" "$LIBS/lib/libSDL3.a"
  -L"$LIBS/lib" -lavformat -lavcodec -lswscale -lswresample -lavutil -lx264)

if [ $SYSTEM = windows ]; then
  "$CC" "${FLAGS[@]}" -I"$SYSROOT/include" -DMINIUPNP_STATICLIB -DWIN32_LEAN_AND_MEAN -static -o "$PS5/build/another-ps5.exe" portable/main.c \
    "${ARCHIVES[@]}" -L"$SYSROOT/lib" -lopus -ljson-c -lminiupnpc -levent -lssl -lcrypto -lz \
    -lws2_32 -liphlpapi -lbcrypt -lcrypt32 -lsecur32 -lwinmm -lole32 -loleaut32 -limm32 -lversion -lsetupapi -luuid -lgdi32 -luser32 \
    -ladvapi32 -lshell32 -lcfgmgr32 -lhid -lpthread -lmfplat -lmfuuid -lmf -lstrmiids -ld3d11 -ldxgi
  "$STRIP" "$PS5/build/another-ps5.exe"
  echo "$PS5/build/another-ps5.exe"
  exit
fi

# The graphics card's library is opened only when it is there, so the helper starts without it.
mkdir -p "$BUILD/va"
for library in libva.so.2 libva-drm.so.2; do
  python3 "$SOURCES/implib/implib-gen.py" -q --target "$(uname -m)" -o "$BUILD/va" "$("$CC" -print-file-name="${library%.2}")"
done
"$CC" "${FLAGS[@]}" -o "$PS5/build/another-ps5" portable/main.c "$BUILD"/va/*.c "$BUILD"/va/*.S "${ARCHIVES[@]}" \
  -Wl,-Bstatic -lopus -ljson-c -lminiupnpc -levent -lssl -lcrypto -lz -Wl,-Bdynamic -lm -ldl -lpthread
"$STRIP" "$PS5/build/another-ps5"
echo "$PS5/build/another-ps5"
