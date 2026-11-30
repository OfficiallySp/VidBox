#!/usr/bin/env bash
# Builds VidBox (Release) on Linux and macOS: the engine library (libVidBoxCore.so / .dylib, CMake) and the app
# (Avalonia, .NET) into build/app/VidBox.
#   ./build.sh                     normal build for this machine (needs .NET 10 installed to run)
#   ./build.sh --release           standalone build in build-release/, packaged to dist/:
#                                    Linux  VidBox-<version>-linux-<arch>.tar.gz
#                                    macOS  VidBox-<version>-osx-<arch>.zip (VidBox.app)
#   ./build.sh --rid <rid>         publish the app for another .NET runtime id (linux-x64, linux-arm64, osx-x64,
#                                  osx-arm64). The engine library on macOS is universal (arm64 + x86_64); on Linux
#                                  it is built for this machine, so cross-arch Linux builds also need a cross
#                                  toolchain (CMAKE_TOOLCHAIN_FILE).
# On Windows use build.cmd. The video engine is Windows-only for now; see docs/PORTING.md.
set -euo pipefail
cd "$(dirname "$0")"
ROOT="$(pwd)"

BUILD_DIR=build
PACKAGE=
SELF_CONTAINED=false
RID=
while [ $# -gt 0 ]; do
  case "$1" in
    --release) BUILD_DIR=build-release; PACKAGE=1; SELF_CONTAINED=true ;;
    --rid) shift; RID="${1:-}" ;;
    -h|--help) sed -n '2,13p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
    *) echo "Usage: ./build.sh [--release] [--rid <rid>]" >&2; exit 1 ;;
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
  x86_64|amd64)  RID_ARCH=x64 ;;
  arm64|aarch64) RID_ARCH=arm64 ;;
  *) echo "ERROR: unsupported CPU '$(uname -m)'." >&2; exit 1 ;;
esac
RID="${RID:-$RID_OS-$RID_ARCH}"
case "$RID" in
  "$RID_OS"-x64|"$RID_OS"-arm64) ;;
  *) echo "ERROR: --rid $RID does not match this OS ($RID_OS-x64 or $RID_OS-arm64)." >&2; exit 1 ;;
esac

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
  if [ "$OS" = Darwin ]; then echo "ERROR: CMake not found: brew install cmake ninja" >&2
  else echo "ERROR: CMake not found: install cmake and ninja-build (e.g. sudo apt install cmake ninja-build g++)" >&2; fi
  exit 1
fi
GENERATOR="Unix Makefiles"
command -v ninja >/dev/null && GENERATOR=Ninja

# A build folder copied from another checkout keeps that location's absolute paths: start it over.
if [ -f "$BUILD_DIR/CMakeCache.txt" ]; then
  home="$(sed -n 's/^CMAKE_HOME_DIRECTORY:INTERNAL=//p' "$BUILD_DIR/CMakeCache.txt")"
  if [ "$(cd "$home" 2>/dev/null && pwd -P)" != "$(pwd -P)" ]; then
    echo "Build folder was configured for a different location; reconfiguring from scratch."
    rm -rf "$BUILD_DIR"
  fi
fi

CMAKE_ARGS=(-S . -B "$BUILD_DIR" -G "$GENERATOR" -DCMAKE_BUILD_TYPE=Release)
if [ "$OS" = Darwin ]; then
  CMAKE_ARGS+=(-DCMAKE_OSX_ARCHITECTURES="arm64;x86_64" -DCMAKE_OSX_DEPLOYMENT_TARGET=13.0)
fi
if [ ! -f "$BUILD_DIR/CMakeCache.txt" ]; then
  cmake "${CMAKE_ARGS[@]}"
fi
cmake --build "$BUILD_DIR" --parallel

# --- The app, published next to a copy of the engine library ---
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
