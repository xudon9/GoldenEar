#!/usr/bin/env bash
set -euo pipefail

# Run on Ubuntu with gcc-mingw-w64-x86-64, make, and nasm installed.
mkdir -p "${1:?Usage: build-ffmpeg-win64.sh OUTPUT_DIRECTORY}"
output=$(cd "$1" && pwd)
script=$(realpath "$0")
sources=$(dirname "$script")
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT
cd "$work"

ffmpeg=ffmpeg-9.0.3
lame=lame-3.100
cross=x86_64-w64-mingw32
jobs=$(nproc)
fetch() {
    local archive=$1 url=$2
    if [[ -f "$sources/$archive" ]]; then
        cp "$sources/$archive" .
    else
        curl --fail --location --silent --show-error --retry 3 -o "$archive" "$url"
    fi
}
fetch "$ffmpeg.tar.xz" "https://ffmpeg.org/releases/$ffmpeg.tar.xz"
fetch "$lame.tar.gz" "https://download.videolan.org/pub/contrib/lame/$lame.tar.gz"
sha256sum --check <<EOF
ca9648b3add91f598ae8fecdddc18d8e58adc210efff22fd14a3ed39664aa7da  $ffmpeg.tar.xz
ddfe36cab873794038ae2c1210557ad34857a4b6bdc515785d1da9e175b1da1e  $lame.tar.gz
EOF
tar -xf "$lame.tar.gz"
tar -xf "$ffmpeg.tar.xz"

lame_prefix="$work/lame-install"
ffmpeg_prefix="$work/ffmpeg-install"
(
    cd "$lame"
    CFLAGS='-O2 -std=gnu11' LDFLAGS='-static-libgcc' ./configure \
        --host="$cross" --prefix="$lame_prefix" \
        --enable-shared --disable-static --disable-frontend --disable-decoder
    make -j "$jobs"
    make install
)
(
    cd "$ffmpeg"
    ./configure --prefix="$ffmpeg_prefix" --target-os=mingw32 --arch=x86_64 \
        --cross-prefix="$cross-" --enable-cross-compile \
        --enable-shared --disable-static --disable-gpl --disable-nonfree \
        --disable-autodetect --disable-network --disable-debug --disable-doc \
        --disable-avdevice --disable-hwaccels --disable-programs --enable-ffmpeg \
        --disable-encoders --enable-encoder=aac,aptx_hd,libmp3lame,pcm_f32le,sbc \
        --enable-libmp3lame --extra-cflags="-I$lame_prefix/include" \
        --extra-ldflags="-L$lame_prefix/lib -static-libgcc"
    make -j "$jobs" V=0
    make install
)

mkdir -p "$output/bin" "$output/licenses" "$output/sources"
cp "$ffmpeg_prefix/bin/ffmpeg.exe" "$ffmpeg_prefix/bin/"*.dll "$lame_prefix/bin/"*.dll "$output/bin/"
cp "$ffmpeg/LICENSE.md" "$output/licenses/ffmpeg-LICENSE.md"
cp "$ffmpeg/COPYING.LGPLv2.1" "$output/licenses/ffmpeg-LGPL-2.1.txt"
cp "$lame/COPYING" "$output/licenses/lame-LGPL-2.0.txt"
cp "$ffmpeg.tar.xz" "$lame.tar.gz" "$script" "$output/sources/"
