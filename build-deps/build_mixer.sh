#!/bin/bash
set -e

SDL_P=/home/starkka15/webos-pdk-runner/build-deps/SDL-1.2.15
OGG_P=/home/starkka15/webos-pdk-runner/build-deps/libogg-1.3.5/arm-build/install
VOR_P=/home/starkka15/webos-pdk-runner/build-deps/libvorbis-1.3.7/arm-build/install
MAD_P=/home/starkka15/webos-pdk-runner/build-deps/libmad-0.15.1b/arm-build/install
SRC=/home/starkka15/webos-pdk-runner/build-deps/SDL_mixer-1.2.12
BUILD=$SRC/arm-build

rm -rf "$BUILD"
mkdir -p "$BUILD"
cd "$BUILD"

$SRC/configure --host=arm-none-linux-gnueabi \
  --prefix="$BUILD/install" \
  --disable-static --enable-shared \
  --enable-music-ogg --disable-music-ogg-shared \
  --enable-music-mp3-mad-gpl \
  --disable-music-mp3 --disable-music-mod --disable-music-midi \
  --disable-music-flac --disable-music-fluidsynth \
  CPPFLAGS="-I$SDL_P/include -I$OGG_P/include -I$VOR_P/include -I$MAD_P/include" \
  CFLAGS="-I$SDL_P/include -I$OGG_P/include -I$VOR_P/include -I$MAD_P/include" \
  LDFLAGS="-L$SDL_P/build/.libs -L$OGG_P/lib -L$VOR_P/lib -L$MAD_P/lib -Wl,-rpath-link,$OGG_P/lib:$VOR_P/lib" \
  SDL_CFLAGS="-I$SDL_P/include -D_GNU_SOURCE=1 -D_REENTRANT" \
  SDL_LIBS="-L$SDL_P/build/.libs -lSDL-1.2 -lpthread"

make -j$(nproc)

echo "=== SDL_mixer NEEDED ==="
readelf -d build/.libs/libSDL_mixer-1.2.so.0.12.0 | grep NEEDED

cp build/.libs/libSDL_mixer-1.2.so.0.12.0 /home/starkka15/webos-pdk-runner/libs/libSDL_mixer-1.2.so.0
echo "Done!"
