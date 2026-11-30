#!/usr/bin/env bash
# Builds the small LGPL FFmpeg VidBox needs on Linux and macOS, as shared libraries:
#   libavcodec (decoders h264, mjpeg, opus; hwaccel h264_nvdec on Linux, h264_videotoolbox on macOS) + libavutil.
# Output: third_party/ffmpeg-<os>-<arch>/{include,lib} (or $1). No GPL parts, no external libraries.
#   scripts/build-ffmpeg.sh [outdir]
# Needs: a C compiler, make, pkg-config, nasm (x86-64 only), curl or wget, git (Linux, for nv-codec-headers).
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
FFMPEG_VERSION="${FFMPEG_VERSION:-8.0}"
NVCODEC_TAG="${NVCODEC_TAG:-n12.2.72.0}"

case "$(uname -s)" in
  Linux) OS=linux ;;
  Darwin) OS=macos ;;
  *) echo "build-ffmpeg.sh is for Linux and macOS" >&2; exit 1 ;;
esac
case "$(uname -m)" in
  x86_64|amd64) ARCH=x64 ;;
  arm64|aarch64) ARCH=arm64 ;;
  *) echo "unsupported CPU $(uname -m)" >&2; exit 1 ;;
esac
OUT="${1:-$ROOT/third_party/ffmpeg-$OS-$ARCH}"
if [ -f "$OUT/include/libavcodec/avcodec.h" ]; then
  echo "FFmpeg already built in $OUT"
  exit 0
fi

WORK="$(mktemp -d "${TMPDIR:-/tmp}/vidbox-ffmpeg.XXXXXX")"
trap 'rm -rf "$WORK"' EXIT
fetch() {
  if command -v curl >/dev/null; then curl -fsSL "$1" -o "$2"; else wget -q "$1" -O "$2"; fi
}

echo "Downloading FFmpeg $FFMPEG_VERSION..."
fetch "https://ffmpeg.org/releases/ffmpeg-$FFMPEG_VERSION.tar.xz" "$WORK/ffmpeg.tar.xz"
tar -xf "$WORK/ffmpeg.tar.xz" -C "$WORK"
SRC="$WORK/ffmpeg-$FFMPEG_VERSION"

FLAGS=(
  --prefix="$OUT"
  --enable-shared --disable-static --enable-pic
  --disable-programs --disable-doc --disable-debug
  --disable-everything --disable-autodetect --disable-network
  --disable-avdevice --disable-avformat --disable-avfilter --disable-swscale --disable-swresample
  --enable-decoder=h264,mjpeg,opus
)
if [ "$OS" = linux ]; then
  echo "Installing nv-codec-headers $NVCODEC_TAG (NVDEC API headers, MIT)..."
  git clone --quiet --depth 1 --branch "$NVCODEC_TAG" https://github.com/FFmpeg/nv-codec-headers.git "$WORK/nvh"
  make -C "$WORK/nvh" install PREFIX="$WORK/nvh-install" >/dev/null
  export PKG_CONFIG_PATH="$WORK/nvh-install/lib/pkgconfig${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}"
  FLAGS+=(--enable-ffnvcodec --enable-cuda --enable-nvdec --enable-hwaccel=h264_nvdec --enable-libdl)
else
  FLAGS+=(--enable-videotoolbox --enable-hwaccel=h264_videotoolbox --install-name-dir=@rpath)
  FLAGS+=(--extra-cflags=-mmacosx-version-min=13.0 --extra-ldflags=-mmacosx-version-min=13.0)
fi
if [ "$ARCH" = x64 ] && ! command -v nasm >/dev/null; then
  echo "WARNING: nasm not found: building without x86 assembly (MJPEG decoding will be slower)" >&2
  FLAGS+=(--disable-x86asm)
fi

echo "Configuring..."
(cd "$SRC" && ./configure "${FLAGS[@]}" >"$WORK/configure.log" 2>&1) || { tail -40 "$WORK/configure.log" >&2; exit 1; }
JOBS="$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)"
echo "Building ($JOBS jobs)..."
make -C "$SRC" -j"$JOBS" >"$WORK/build.log" 2>&1 || { tail -40 "$WORK/build.log" >&2; exit 1; }
make -C "$SRC" install >/dev/null
cp "$SRC/COPYING.LGPLv2.1" "$OUT/LICENSE.txt"
echo "FFmpeg $FFMPEG_VERSION -> $OUT"
