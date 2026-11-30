#!/usr/bin/env bash
# Checks the Windows engine from a Mac.
#
# The video engine (VidBoxCore.dll) is Windows-only: it renders with D3D11 and runs frame generation on an NVIDIA
# (CUDA, Video Effects SDK) or AMD (AMF FRC) GPU. build.sh builds the macOS app with the stub engine
# (src/platform/engine_unsupported.cpp); this script checks the real one instead:
#
#   scripts/macos-check.sh         1. compile every Windows engine source for x64 with MinGW-w64 (compile only; the
#                                     real build is MSVC + CUDA on Windows, build.cmd)
#                                  2. compile the engine's D3D11 shaders (glslang's HLSL front end)
#                                  3. build the Avalonia UI for this Mac
#   scripts/macos-check.sh ui      run the UI against a simulated engine that has a session running (no video; see
#                                  Native/SimulatedEngine.cs). VIDBOX_SIMULATE_GPU=amd|nvidia|intel picks the GPU.
#
# Needs Homebrew (`brew install mingw-w64 glslang`) and the .NET 10 SDK. Header downloads are cached in build-mac/deps:
# FFmpeg 8.1 (BtbN's win64 LGPL shared build, the one README.md asks for), the CUDA 13.0 runtime headers (NVIDIA's
# redistributable archives) and libdatachannel. The NVIDIA Video Effects SDK is not used (it can't be downloaded
# without an NGC account): the engine is checked without it, the configuration CMake uses when sdk/vfx is missing.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT="$ROOT/build-mac"
DEPS="$OUT/deps"
mkdir -p "$DEPS"

CUDA_VER=13.0.2   # redistrib_<ver>.json: cuda_cudart + cuda_crt (host_config.h etc. moved there in CUDA 13)
FFMPEG_ZIP=ffmpeg-n8.1-latest-win64-lgpl-shared-8.1.zip
LIBDATACHANNEL_TAG=v0.23.2

find_dotnet() {
  if command -v dotnet >/dev/null 2>&1; then command -v dotnet
  elif [ -x "$HOME/.dotnet/dotnet" ]; then echo "$HOME/.dotnet/dotnet"
  else echo "error: .NET 10 SDK not found (https://dot.net, or dotnet-install.sh --channel 10.0)" >&2; exit 1
  fi
}

if [ "${1:-}" = "ui" ]; then
  DOTNET="$(find_dotnet)"
  export DOTNET_CLI_TELEMETRY_OPTOUT=1 DOTNET_NOLOGO=1
  VIDBOX_SIMULATE=1 exec "$DOTNET" run --project "$ROOT/ui/VidBox.UI" -c Debug
fi

for tool in x86_64-w64-mingw32-g++ glslangValidator curl unzip python3; do
  command -v "$tool" >/dev/null || { echo "error: $tool not found (brew install mingw-w64 glslang)" >&2; exit 1; }
done

# ------------------------------------------------------------------ headers
fetch() {  # url dest sha256(optional)
  [ -f "$2" ] && return 0
  echo "  downloading $(basename "$2")"
  curl -fsSL --retry 3 -o "$2.part" "$1"
  if [ -n "${3:-}" ]; then
    echo "$3  $2.part" | shasum -a 256 -c - >/dev/null || { echo "error: checksum mismatch for $1" >&2; rm -f "$2.part"; exit 1; }
  fi
  mv "$2.part" "$2"
}

if [ ! -f "$DEPS/ffmpeg/include/libavcodec/avcodec.h" ]; then
  echo "FFmpeg 8.1 headers"
  url=$(curl -fsSL https://api.github.com/repos/BtbN/FFmpeg-Builds/releases/latest |
        python3 -I -c "import sys,json; print(next(a['browser_download_url'] for a in json.load(sys.stdin)['assets'] if a['name']=='$FFMPEG_ZIP'))")
  fetch "$url" "$DEPS/$FFMPEG_ZIP"
  rm -rf "$DEPS/ffmpeg.tmp" && mkdir -p "$DEPS/ffmpeg.tmp"
  unzip -q "$DEPS/$FFMPEG_ZIP" '*/include/*' -d "$DEPS/ffmpeg.tmp"
  rm -rf "$DEPS/ffmpeg" && mv "$DEPS/ffmpeg.tmp"/* "$DEPS/ffmpeg" && rmdir "$DEPS/ffmpeg.tmp"
fi

if [ ! -f "$DEPS/cuda/include/cuda_runtime.h" ]; then
  echo "CUDA $CUDA_VER runtime headers"
  base=https://developer.download.nvidia.com/compute/cuda/redist
  curl -fsSL "$base/redistrib_$CUDA_VER.json" -o "$DEPS/redistrib.json"
  rm -rf "$DEPS/cuda.tmp" && mkdir -p "$DEPS/cuda.tmp/include"
  for pkg in cuda_cudart cuda_crt; do
    read -r rel sha < <(python3 -I -c "import json,sys; p=json.load(open(sys.argv[1]))[sys.argv[2]]['windows-x86_64']; print(p['relative_path'], p['sha256'])" "$DEPS/redistrib.json" "$pkg")
    fetch "$base/$rel" "$DEPS/$(basename "$rel")" "$sha"
    unzip -q -o "$DEPS/$(basename "$rel")" '*/include/*' -d "$DEPS/cuda.tmp/$pkg"
    cp -R "$DEPS/cuda.tmp/$pkg"/*/include/. "$DEPS/cuda.tmp/include/"
  done
  rm -rf "$DEPS/cuda" && mkdir -p "$DEPS/cuda" && mv "$DEPS/cuda.tmp/include" "$DEPS/cuda/include" && rm -rf "$DEPS/cuda.tmp"
fi

if [ ! -f "$DEPS/libdatachannel/include/rtc/rtc.hpp" ]; then
  echo "libdatachannel $LIBDATACHANNEL_TAG headers"
  rm -rf "$DEPS/libdatachannel"
  git -c advice.detachedHead=false clone -q --depth 1 --branch "$LIBDATACHANNEL_TAG" \
    https://github.com/paullouisageneau/libdatachannel.git "$DEPS/libdatachannel" 2>/dev/null
fi

# ------------------------------------------------------------------ 1. engine sources
echo "Engine: compiling the Windows engine for x86_64-w64-mingw32"
CXXFLAGS=(-std=c++20 -fsyntax-only -Wall -Wno-unknown-pragmas -Wno-missing-field-initializers -Wno-cast-function-type
          -DUNICODE -D_UNICODE -DNOMINMAX -DWIN32_LEAN_AND_MEAN -D_CRT_SECURE_NO_WARNINGS
          '-DVIDBOX_VFX_SDK_DIR=""' -DVIDBOX_HAVE_NVVFX=0
          -I"$ROOT/src" -isystem "$ROOT/third_party/json" -isystem "$ROOT/third_party"
          -isystem "$DEPS/ffmpeg/include" -isystem "$DEPS/cuda/include" -isystem "$DEPS/libdatachannel/include")
fail=0
for f in "$ROOT"/src/*.cpp "$ROOT"/src/platform/platform_win32.cpp; do
  if x86_64-w64-mingw32-g++ "${CXXFLAGS[@]}" "$f" 2>"$OUT/$(basename "$f").log"; then
    if [ -s "$OUT/$(basename "$f").log" ]; then echo "  ok (warnings)  ${f#$ROOT/}"; sed 's/^/      /' "$OUT/$(basename "$f").log" | grep -E "warning" | head -20
    else echo "  ok             ${f#$ROOT/}"; fi
  else
    echo "  FAILED         ${f#$ROOT/}"; sed 's/^/      /' "$OUT/$(basename "$f").log" | grep -E "error" | head -30
    fail=1
  fi
done
echo "  (src/kernels.cu is CUDA device code: it needs nvcc and is only built on Windows)"

# ------------------------------------------------------------------ 2. shaders
# HLSL lives in C++ raw strings delimited by R"HLSL( ... )HLSL"; each one is followed by the entry points to check:
#   // shader-check: <stage> <entry> [<stage> <entry> ...]      stages: vert frag comp
echo "Shaders: compiling embedded HLSL with glslang"
python3 -I - "$ROOT/src" "$OUT/hlsl" <<'PY' || fail=1
import os, re, subprocess, sys
src, out = sys.argv[1], sys.argv[2]
os.makedirs(out, exist_ok=True)
bad = 0
for name in sorted(os.listdir(src)):
    if not name.endswith((".cpp", ".h")): continue
    text = open(os.path.join(src, name), encoding="utf-8").read()
    for i, m in enumerate(re.finditer(r'R"HLSL\((.*?)\)HLSL"[^\n]*\n\s*// shader-check:([^\n]*)', text, re.S)):
        path = os.path.join(out, f"{name}.{i}.hlsl")
        open(path, "w").write(m.group(1))
        tokens = m.group(2).split()
        for stage, entry in zip(tokens[0::2], tokens[1::2]):
            r = subprocess.run(["glslangValidator", "-D", "-V", "--auto-map-bindings", "--hlsl-iomap", "-S", stage,
                                "-e", entry, "-o", os.devnull, path], capture_output=True, text=True)
            ok = r.returncode == 0
            print(f"  {'ok    ' if ok else 'FAILED'}         {name} {entry} ({stage})")
            if not ok:
                bad = 1
                print("      " + "\n      ".join(l for l in r.stdout.splitlines() if "ERROR" in l))
sys.exit(bad)
PY

# ------------------------------------------------------------------ 3. UI
echo "UI: building ui/VidBox.UI for macOS"
DOTNET="$(find_dotnet)"
export DOTNET_CLI_TELEMETRY_OPTOUT=1 DOTNET_NOLOGO=1
if "$DOTNET" build "$ROOT/ui/VidBox.UI" -c Debug -v q -nologo -clp:NoSummary >"$OUT/ui-build.log" 2>&1; then
  echo "  ok             ui/VidBox.UI ($(grep -c 'warning' "$OUT/ui-build.log" || true) warning lines)"
else
  echo "  FAILED         ui/VidBox.UI"; grep -E "error" "$OUT/ui-build.log" | sed 's/^/      /' | head -30
  fail=1
fi

if [ $fail -ne 0 ]; then echo "macOS check: FAILED (logs in build-mac/)"; exit 1; fi
echo "macOS check: all passed. Run the UI with: scripts/macos-check.sh ui"
