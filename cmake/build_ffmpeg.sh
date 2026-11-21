#!/usr/bin/env bash
# Configures, builds and installs a minimal static FFmpeg for the video window:
# libavcodec (H.264, HEVC, MPEG-1/2 video decoders and parsers), libswscale and
# libavutil. Run by CMake's ExternalProject through MSYS2's bash.
#
#   build_ffmpeg.sh <source dir> <build dir> <install prefix> <jobs>
set -euo pipefail
export PATH="/mingw64/bin:/usr/bin:$PATH"

src=$(cygpath -u "$1")
build=$(cygpath -u "$2")
prefix=$(cygpath -m "$3")
jobs=${4:-8}
mkdir -p "$build"
cd "$build"

if [ ! -f ffbuild/config.mak ]; then
  "$src/configure" \
    --prefix="$prefix" \
    --target-os=mingw32 --arch=x86_64 --cc=gcc --cxx=g++ \
    --enable-static --disable-shared \
    --disable-programs --disable-doc --disable-debug \
    --disable-autodetect --disable-network \
    --disable-everything \
    --disable-avdevice --disable-avformat --disable-avfilter --disable-swresample \
    --enable-avcodec --enable-avutil --enable-swscale \
    --enable-decoder=h264,hevc,mpeg1video,mpeg2video \
    --enable-parser=h264,hevc,mpegvideo \
    --enable-w32threads
fi
make -j"$jobs"
make install
