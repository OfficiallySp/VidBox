#!/usr/bin/env bash
# Builds VidBox (Release) on Linux and macOS: the engine library (libVidBoxCore.so / .dylib, CMake) and the app
# (Avalonia, .NET) into build/app/VidBox.
#   ./build.sh                 normal build for this machine (needs .NET 10 installed to run)
#   ./build.sh --release       standalone build in build-release/, packaged to dist/:
#                                Linux  VidBox-<version>-linux-<arch>.tar.gz
#                                macOS  VidBox-<version>-osx-<arch>.zip (VidBox.app)
#   ./build.sh --unsupported   the app with settings only, no video engine (no FFmpeg, vcpkg or CUDA needed)
#
# The first run also builds the dependencies (a few minutes, cached afterwards):
#   FFmpeg           scripts/build-ffmpeg.sh -> third_party/ffmpeg-<os>-<arch>
#   libdatachannel   vcpkg (VCPKG_ROOT, or a clone in .vcpkg/) -> vcpkg_installed/<triplet>
# Linux also needs the CUDA Toolkit (12.8 or later; nvcc on PATH, in CUDA_PATH or /usr/local/cuda) and the X11 /
# OpenGL development packages; macOS needs the Xcode command line tools. See README.
# On Windows use build.cmd.
set -euo pipefail
cd "$(dirname "$0")"
ROOT="$(pwd)"

BUILD_DIR=build
PACKAGE=
SELF_CONTAINED=false
ENGINE=native
while [ $# -gt 0 ]; do
  case "$1" in
    --release) BUILD_DIR=build-release; PACKAGE=1; SELF_CONTAINED=true ;;
    --unsupported) ENGINE=unsupported ;;
    -h|--help) sed -n '2,18p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
    *) echo "Usage: ./build.sh [--release] [--unsupported]" >&2; exit 1 ;;
  esac
  shift
done

OS="$(uname -s)"
case "$OS" in
  Linux)  RID_OS=linux ;;
  Darwin) RID_OS=osx ;;
  *) echo "ERROR: unsupported OS '$OS'. On Windows use build.cmd." >&2; exit 1 ;;
esac
case "$(uname -m)" in
  x86_64|amd64)  ARCH=x64 ;;
  arm64|aarch64) ARCH=arm64 ;;
  *) echo "ERROR: unsupported CPU '$(uname -m)'." >&2; exit 1 ;;
esac
RID="$RID_OS-$ARCH"

# --- .NET SDK first, so a missing SDK fails fast ---
DOTNET="$(command -v dotnet || true)"
[ -z "$DOTNET" ] && [ -x "$HOME/.dotnet/dotnet" ] && DOTNET="$HOME/.dotnet/dotnet"
[ -z "$DOTNET" ] && [ -x /usr/local/share/dotnet/dotnet ] && DOTNET=/usr/local/share/dotnet/dotnet
if [ -z "$DOTNET" ]; then
  echo "ERROR: .NET SDK not found. Install the .NET 10 SDK: https://dotnet.microsoft.com/download" >&2
  exit 1
fi
if ! "$DOTNET" --list-sdks | grep -q '^10\.'; then
  echo "ERROR: The .NET 10 SDK is required: https://dotnet.microsoft.com/download" >&2
  exit 1
fi

# --- CMake and a generator ---
if ! command -v cmake >/dev/null; then
  if [ "$OS" = Darwin ]; then echo "ERROR: CMake not found: brew install cmake ninja nasm pkg-config" >&2
  else echo "ERROR: CMake not found. See README for the packages to install." >&2; fi
  exit 1
fi
GENERATOR="Unix Makefiles"
command -v ninja >/dev/null && GENERATOR=Ninja

CMAKE_ARGS=(-S . -B "$BUILD_DIR" -G "$GENERATOR" -DCMAKE_BUILD_TYPE=Release -DVIDBOX_ENGINE="$ENGINE")
if [ "$OS" = Darwin ]; then
  CMAKE_ARGS+=(-DCMAKE_OSX_ARCHITECTURES="$([ "$ARCH" = arm64 ] && echo arm64 || echo x86_64)" -DCMAKE_OSX_DEPLOYMENT_TARGET=13.0)
fi
[ -n "$PACKAGE" ] && CMAKE_ARGS+=(-DVIDBOX_USE_LOCAL_SDK=OFF)

if [ "$ENGINE" = native ]; then
  # --- FFmpeg ---
  "$ROOT/scripts/build-ffmpeg.sh"

  # --- vcpkg: libdatachannel + OpenSSL, static ---
  if [ "$OS" = Darwin ]; then TRIPLET="$ARCH-osx"; else TRIPLET="$ARCH-linux-pic"; fi
  if [ ! -d "vcpkg_installed/$TRIPLET/share/libdatachannel" ]; then
    VCPKG=""
    [ -n "${VCPKG_ROOT:-}" ] && [ -x "$VCPKG_ROOT/vcpkg" ] && VCPKG="$VCPKG_ROOT/vcpkg"
    if [ -z "$VCPKG" ]; then
      if [ ! -x .vcpkg/vcpkg ]; then
        echo "Setting up vcpkg in .vcpkg/..."
        [ -d .vcpkg ] || git clone --quiet https://github.com/microsoft/vcpkg.git .vcpkg
        ./.vcpkg/bootstrap-vcpkg.sh -disableMetrics >/dev/null
      fi
      VCPKG="$ROOT/.vcpkg/vcpkg"
    fi
    echo "Building libdatachannel and OpenSSL with vcpkg ($TRIPLET; the first time takes a while)..."
    [ "$ARCH" = arm64 ] && [ "$OS" = Linux ] && export VCPKG_FORCE_SYSTEM_BINARIES=1
    "$VCPKG" install --triplet "$TRIPLET" --overlay-triplets="$ROOT/triplets" --x-install-root="$ROOT/vcpkg_installed"
  fi
  CMAKE_ARGS+=(-DVIDBOX_VCPKG_TRIPLET="$TRIPLET")

  # --- CUDA (Linux) ---
  if [ "$OS" = Linux ]; then
    NVCC="$(command -v nvcc || true)"
    [ -z "$NVCC" ] && [ -n "${CUDA_PATH:-}" ] && [ -x "$CUDA_PATH/bin/nvcc" ] && NVCC="$CUDA_PATH/bin/nvcc"
    [ -z "$NVCC" ] && [ -x /usr/local/cuda/bin/nvcc ] && NVCC=/usr/local/cuda/bin/nvcc
    if [ -z "$NVCC" ]; then
      echo "ERROR: CUDA Toolkit not found (nvcc). Install CUDA 12.8 or later, or set CUDA_PATH." >&2
      exit 1
    fi
    CMAKE_ARGS+=(-DCMAKE_CUDA_COMPILER="$NVCC")
    [ -n "${VIDBOX_NVVFX_DIR:-}" ] && CMAKE_ARGS+=(-DVIDBOX_NVVFX_DIR="$VIDBOX_NVVFX_DIR")
  fi
fi

# A build folder copied from another checkout (or built for the other engine) starts over.
if [ -f "$BUILD_DIR/CMakeCache.txt" ]; then
  home="$(sed -n 's/^CMAKE_HOME_DIRECTORY:INTERNAL=//p' "$BUILD_DIR/CMakeCache.txt")"
  engine="$(sed -n 's/^VIDBOX_ENGINE:STRING=//p' "$BUILD_DIR/CMakeCache.txt")"
  if [ -z "$home" ] || [ "$(cd "$home" 2>/dev/null && pwd -P)" != "$(pwd -P)" ] || [ "$engine" != "$ENGINE" ]; then
    echo "Build folder was configured differently; reconfiguring from scratch."
    rm -rf "$BUILD_DIR"
  fi
fi
cmake "${CMAKE_ARGS[@]}"
# Ninja: keep going after an error, so one build shows every compile error.
if [ "$GENERATOR" = Ninja ]; then cmake --build "$BUILD_DIR" --parallel -- -k 0; else cmake --build "$BUILD_DIR" --parallel; fi

# --- The app, published next to the engine library (and FFmpeg) ---
# Release builds are self-contained (users need no .NET install); a stale folder is cleared first.
[ -n "$PACKAGE" ] && rm -rf "$BUILD_DIR/app"
export DOTNET_CLI_TELEMETRY_OPTOUT=1 DOTNET_NOLOGO=1
"$DOTNET" publish ui/VidBox.UI/VidBox.UI.csproj -c Release -r "$RID" --self-contained "$SELF_CONTAINED" \
  -p:NativeBuildDir="$ROOT/$BUILD_DIR" -p:DebugType=None -o "$BUILD_DIR/app" -v q
echo
echo "Built: $ROOT/$BUILD_DIR/app/VidBox"

if [ -n "$PACKAGE" ]; then
  echo "Packaging..."
  "$ROOT/scripts/package.sh" "$ROOT/$BUILD_DIR" "$ROOT/dist" "$RID"
fi
