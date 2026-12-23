#!/bin/sh
set -e
cd "$(dirname "$0")/.."
ENGINE=${CONTAINER_ENGINE:-docker}
IMAGE=redbound-appimage
command -v "$ENGINE" >/dev/null 2>&1 || { echo "$ENGINE is required (sudo apt install docker.io)"; exit 1; }
"$ENGINE" build -t "$IMAGE" platforms/linux/container
"$ENGINE" run --rm --user "$(id -u):$(id -g)" -e HOME=/tmp -v "$PWD:/src" -w /src "$IMAGE" sh -ec '
  ./scripts/setup-sdl2.sh
  PREFIX=/src/build-appimage/sdl2-install
  cmake -S third_party/SDL2 -B build-appimage/sdl2 -G Ninja -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_INSTALL_PREFIX="$PREFIX" -DCMAKE_INSTALL_LIBDIR=lib -DSDL_STATIC=OFF -DSDL_TEST=OFF
  cmake --build build-appimage/sdl2
  cmake --install build-appimage/sdl2 >/dev/null
  export PKG_CONFIG_PATH="$PREFIX/lib/pkgconfig" LD_LIBRARY_PATH="$PREFIX/lib"
  BUILD_DIR=build-appimage/redbound ./scripts/package-linux.sh
'
