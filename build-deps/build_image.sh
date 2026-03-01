#!/bin/bash
set -e

SDL_P=/home/starkka15/webos-pdk-runner/build-deps/SDL-1.2.15
SRC=/home/starkka15/webos-pdk-runner/build-deps/SDL_image-1.2.12
BUILD=$SRC/arm-build
LINKLIBS=/home/starkka15/webos-pdk-runner/build-deps/linklibs

rm -rf "$BUILD"
mkdir -p "$BUILD"
cd "$BUILD"

JPEG_P=/home/starkka15/webos-pdk-runner/build-deps/jpeg-8d/install

$SRC/configure --host=arm-none-linux-gnueabi --prefix="$BUILD/install" \
  --disable-static --enable-shared \
  --enable-png --enable-jpg --enable-bmp --enable-gif \
  --disable-png-shared --disable-jpg-shared --disable-tif --disable-webp \
  CPPFLAGS="-I$SDL_P/include -I/opt/PalmPDK/include -I$JPEG_P/include" \
  CFLAGS="-I$SDL_P/include -I/opt/PalmPDK/include -I$JPEG_P/include" \
  LDFLAGS="-L$JPEG_P/lib -L$LINKLIBS -L$SDL_P/build/.libs" \
  SDL_CFLAGS="-I$SDL_P/include -D_GNU_SOURCE=1 -D_REENTRANT" \
  SDL_LIBS="-L$SDL_P/build/.libs -lSDL-1.2 -lpthread" \
  LIBS="-lpng12 -lz -ljpeg"

make -j$(nproc)

echo "=== SDL_image NEEDED ==="
readelf -d .libs/libSDL_image-1.2.so.0.8.4 | grep NEEDED

cp .libs/libSDL_image-1.2.so.0.8.4 /home/starkka15/webos-pdk-runner/libs/libSDL_image-1.2.so.0
echo "Done!"
