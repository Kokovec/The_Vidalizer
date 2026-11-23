#!/usr/bin/env bash
# Configures, builds and installs a minimal static FFmpeg for the video window:
# libavcodec (H.264, HEVC, MPEG-1/2 video and MPEG audio, AAC, AC-3/E-AC-3
# decoders and parsers), libswscale and libavutil. Run by CMake's ExternalProject
# through MSYS2's bash. Reconfigures when the options below change.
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

options=(
    --prefix="$prefix"
    --target-os=mingw32 --arch=x86_64 --cc=gcc --cxx=g++
    --enable-static --disable-shared
    --disable-programs --disable-doc --disable-debug
    --disable-autodetect --disable-network
    --disable-everything
    --disable-avdevice --disable-avformat --disable-avfilter --disable-swresample
    --enable-avcodec --enable-avutil --enable-swscale
    --enable-decoder=h264,hevc,mpeg1video,mpeg2video
    --enable-parser=h264,hevc,mpegvideo
    --enable-decoder=mp1float,mp2float,mp3float,aac,aac_latm,ac3,eac3
    --enable-parser=mpegaudio,aac,aac_latm,ac3
    --enable-encoder=mjpeg
    --enable-w32threads
)
if [ ! -f ffbuild/config.mak ] || [ "$(cat vid_options.txt 2>/dev/null)" != "${options[*]}" ]; then
  "$src/configure" "${options[@]}"
  echo "${options[*]}" > vid_options.txt
fi
make -j"$jobs"
make install
