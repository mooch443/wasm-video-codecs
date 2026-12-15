#!/usr/bin/env bash
# Run from the repository root with Emscripten 7.0.4 active.
set -euo pipefail
root=$(cd "$(dirname "$0")" && pwd)
work="$root/build"
prefix="$work/install"
dist="$root/dist"
emscripten_version=7.0.4
ffmpeg_revision=f893221c8d89cb798b829bebe71d55e1a3f242fd
x264_revision=baee400fa9ced6f5481a728138fed6e867b0ff7f
package="wasm-video-codecs-emscripten-$emscripten_version"
signature_flag=-Werror=cast-function-type-mismatch
if [[ $(emcc -dumpversion) != "$emscripten_version" ]]; then
    echo "Activate Emscripten $emscripten_version before building the codecs." >&2
    exit 1
fi
mkdir -p "$work" "$dist"
if [[ ! -d "$work/x264" ]]; then
    git clone https://github.com/mirror/x264.git "$work/x264"
fi
git -C "$work/x264" checkout --detach "$x264_revision"
if [[ ! -d "$work/ffmpeg" ]]; then
    git clone --depth 1 --branch n7.1.2 https://github.com/FFmpeg/FFmpeg.git "$work/ffmpeg"
fi
if [[ $(git -C "$work/ffmpeg" rev-parse HEAD) != "$ffmpeg_revision" ]]; then
    echo "Expected FFmpeg n7.1.2 at $ffmpeg_revision." >&2
    exit 1
fi
(
    cd "$work/x264"
    if [[ -f config.mak ]] && ! grep -Fq -- "$signature_flag" config.mak; then
        emmake make clean
    fi
    emconfigure ./configure --host=wasm32-unknown-linux --prefix="$prefix" \
        --enable-static --disable-thread --disable-cli --disable-asm --disable-opencl \
        --extra-cflags="-pthread -fPIC $signature_flag" --extra-ldflags=-pthread
    emmake make -j4 install
)
(
    cd "$work/ffmpeg"
    if [[ -f ffbuild/config.mak ]] && ! grep -Fq -- "$signature_flag" ffbuild/config.mak; then
        emmake make clean
    fi
    export EM_PKG_CONFIG_PATH="$prefix/lib/pkgconfig" PKG_CONFIG_LIBDIR="$prefix/lib/pkgconfig" PKG_CONFIG_PATH=
    emconfigure ./configure --prefix="$prefix" --cc=emcc --cxx=em++ --extra-cxxflags="$signature_flag" --ar=emar \
        --ranlib=emranlib --nm=emnm --arch=wasm32 --target-os=none --enable-cross-compile \
        --enable-static --disable-shared --disable-programs --disable-doc --disable-debug \
        --disable-autodetect --disable-network --disable-asm --disable-avdevice --disable-avfilter \
        --enable-pthreads --enable-gpl --enable-libx264 --pkg-config-flags=--static \
        --extra-cflags="-pthread -fPIC $signature_flag" --extra-ldflags=-pthread
    emmake make -j4 install
)

stage=$(mktemp -d "$work/package.XXXXXX")
trap 'rm -rf "$stage"' EXIT
mkdir -p "$stage/$package/licenses" "$stage/$package-source"
cp -R "$prefix/." "$stage/$package/"
cp -R "$root/include/wasm-video-codecs" "$stage/$package/include/"
# Resolve paths relative to the extracted SDK rather than the build machine.
for config in "$stage/$package"/lib/pkgconfig/*.pc; do
    sed -e 's@^prefix=.*@prefix=${pcfiledir}/../..@' \
        -e 's@^exec_prefix=.*@exec_prefix=${prefix}@' \
        -e 's@^libdir=.*@libdir=${prefix}/lib@' \
        -e 's@^includedir=.*@includedir=${prefix}/include@' "$config" > "$config.tmp"
    mv "$config.tmp" "$config"
done
cp "$work/ffmpeg"/COPYING.* "$stage/$package/licenses/"
cp "$work/x264/COPYING" "$stage/$package/licenses/x264-COPYING"
cp "$root/README.md" "$stage/$package/"

for lib in avcodec avformat avutil swresample swscale x264; do
    if [[ ! -s "$stage/$package/lib/lib$lib.a" ]]; then
        echo "The codec build did not install lib$lib.a." >&2
        exit 1
    fi
done
PKG_CONFIG_PATH= PKG_CONFIG_LIBDIR="$stage/$package/lib/pkgconfig" \
    pkg-config --static --cflags --libs libavformat libavcodec libswscale libswresample libavutil x264

git -C "$work/ffmpeg" archive --prefix=ffmpeg/ "$ffmpeg_revision" | tar -xf - -C "$stage/$package-source"
git -C "$work/x264" archive --prefix=x264/ "$x264_revision" | tar -xf - -C "$stage/$package-source"
cp "$root/build-codecs.sh" "$root/README.md" "$root/LICENSE" "$stage/$package-source/"
cp -R "$root/include" "$stage/$package-source/"
tar -czf "$dist/$package.tar.gz" -C "$stage" "$package"
tar -czf "$dist/$package-source.tar.gz" -C "$stage" "$package-source"
(cd "$dist" && shasum -a 256 "$package.tar.gz" "$package-source.tar.gz" > SHA256SUMS)
