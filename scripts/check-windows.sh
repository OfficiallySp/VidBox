#!/usr/bin/env bash
# Checks the Windows engine from Linux or macOS, without a Windows machine:
#   1. compiles each Windows engine source for x64 with MinGW-w64 (syntax and types only; the real build is MSVC +
#      CUDA on Windows, build.cmd)
#   2. compiles the HLSL embedded in the sources (glslang's HLSL front end)
#   3. builds the Avalonia UI, if the .NET 10 SDK is installed
#
# Needs x86_64-w64-mingw32-g++, glslangValidator, curl, unzip, git and python3 (Fedora: mingw64-gcc-c++ glslang;
# Homebrew: mingw-w64 glslang). Downloads go to $VIDBOX_CHECK_OUT/deps (default build-check/): FFmpeg 8.1 headers
# (BtbN's win64 LGPL shared build, the one README.md asks for), the CUDA 13.0 runtime headers (NVIDIA's
# redistributable archives) and libdatachannel's headers. The NVIDIA Video Effects and NGX SDKs are not used (they
# can't be downloaded without an NVIDIA account): the engine is checked as CMake builds it without them.
#
# HLSL lives in C++ raw strings R"HLSL( ... )HLSL", each followed by a line naming what to compile:
#   // shader-check: <stage> <entry>[:<DEFINE>] ...      stages: vert frag comp
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT="${VIDBOX_CHECK_OUT:-$ROOT/build-check}"
DEPS="$OUT/deps"
mkdir -p "$DEPS"

CUDA_VER=13.0.2   # redistrib_<ver>.json: cuda_cudart + cuda_crt (host_config.h etc. moved there in CUDA 13)
FFMPEG_ZIP=ffmpeg-n8.1-latest-win64-lgpl-shared-8.1.zip
LIBDATACHANNEL_TAG=v0.23.2

for tool in x86_64-w64-mingw32-g++ glslangValidator curl unzip git python3; do
  command -v "$tool" >/dev/null || { echo "error: $tool not found" >&2; exit 1; }
done

sha256() { if command -v sha256sum >/dev/null; then sha256sum "$1"; else shasum -a 256 "$1"; fi | cut -d' ' -f1; }

fetch() {  # url dest [sha256]
  [ -f "$2" ] && return 0
  echo "  downloading $(basename "$2")"
  curl -fsSL --retry 3 -o "$2.part" "$1"
  if [ -n "${3:-}" ] && [ "$(sha256 "$2.part")" != "$3" ]; then
    echo "error: checksum mismatch for $1" >&2
    rm -f "$2.part"
    exit 1
  fi
  mv "$2.part" "$2"
}

# ------------------------------------------------------------------ headers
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
# What CMakeLists.txt compiles on Windows without the NVIDIA SDKs, except kernels.cu (CUDA device code: nvcc only).
SOURCES=(
  src/common.cpp src/settings.cpp src/platform/win32/platform_win32.cpp
  src/vidbox_api.cpp src/core.cpp src/kvm.cpp src/kvmaudio.cpp src/net_common.cpp src/capture_common.cpp
  src/audio_common.cpp src/decoder.cpp src/pipeline.cpp src/gpu/gpu_image.cpp
  src/platform/win32/host_win32.cpp src/platform/win32/renderer_d3d12.cpp src/platform/win32/net_winhttp.cpp
  src/platform/win32/capture_mf.cpp src/platform/win32/audio_wasapi.cpp src/platform/win32/keymap_win32.cpp
  src/gpu/gpu_cuda.cpp src/platform/win32/gpu_d3d12.cpp src/platform/win32/gpu_select.cpp
  src/vfx_select.cpp src/platform/win32/vfx_amd.cpp src/nr_none.cpp
)
echo "Engine: compiling the Windows engine for x86_64-w64-mingw32"
CXXFLAGS=(-std=c++20 -fsyntax-only -Wall -Wextra -Wno-unused-parameter -Wno-unknown-pragmas
          -Wno-missing-field-initializers -Wno-cast-function-type
          -DUNICODE -D_UNICODE -DNOMINMAX -DWIN32_LEAN_AND_MEAN -D_CRT_SECURE_NO_WARNINGS
          -DVIDBOX_GPU_CUDA -DVIDBOX_GPU_D3D12 -DVIDBOX_HAVE_AMF '-DVIDBOX_VFX_SDK_DIR=""'
          -I"$ROOT/src" -isystem "$ROOT/third_party/json" -isystem "$ROOT/third_party"
          -isystem "$DEPS/ffmpeg/include" -isystem "$DEPS/cuda/include" -isystem "$DEPS/libdatachannel/include"
          ${VIDBOX_CHECK_CXXFLAGS:-})
fail=0
mkdir -p "$OUT/logs"
for rel in "${SOURCES[@]}" ${VIDBOX_CHECK_EXTRA_SOURCES:-}; do
  log="$OUT/logs/$(echo "$rel" | tr '/' '_').log"
  if x86_64-w64-mingw32-g++ "${CXXFLAGS[@]}" "$ROOT/$rel" 2>"$log"; then
    if grep -q "warning" "$log"; then
      echo "  ok (warnings)  $rel"
      grep -E "warning" "$log" | sed 's/^/      /' | head -20
    else
      echo "  ok             $rel"
    fi
  else
    echo "  FAILED         $rel"
    grep -E "error" "$log" | sed 's/^/      /' | head -30
    fail=1
  fi
done

# ------------------------------------------------------------------ 2. shaders
echo "Shaders: compiling embedded HLSL with glslang"
python3 -I - "$ROOT/src" "$OUT/hlsl" <<'PY' || fail=1
import os, re, subprocess, sys
src, out = sys.argv[1], sys.argv[2]
os.makedirs(out, exist_ok=True)
bad = 0
for dirpath, _, names in sorted(os.walk(src)):
    for name in sorted(names):
        if not name.endswith((".cpp", ".h", ".mm")): continue
        path = os.path.join(dirpath, name)
        rel = os.path.relpath(path, src)
        text = open(path, encoding="utf-8").read()
        pattern = r'R"HLSL\((.*?)\)HLSL"[^\n]*\n\s*// shader-check:([^\n]*)'
        for i, m in enumerate(re.finditer(pattern, text, re.S)):
            hlsl = os.path.join(out, f"{rel.replace(os.sep, '_')}.{i}.hlsl")
            open(hlsl, "w").write(m.group(1))
            tokens = m.group(2).split()
            for stage, spec in zip(tokens[0::2], tokens[1::2]):
                entry, _, define = spec.partition(":")
                cmd = ["glslangValidator", "-D", "-V", "--auto-map-bindings", "--hlsl-iomap", "-S", stage, "-e", entry]
                if define: cmd.append("-D" + define)
                r = subprocess.run(cmd + ["-o", os.devnull, hlsl], capture_output=True, text=True)
                ok = r.returncode == 0
                print(f"  {'ok    ' if ok else 'FAILED'}         {rel} {entry} ({stage})")
                if not ok:
                    bad = 1
                    print("      " + "\n      ".join(l for l in r.stdout.splitlines() if "ERROR" in l))
sys.exit(bad)
PY

# ------------------------------------------------------------------ 3. UI
if command -v dotnet >/dev/null 2>&1 || [ -x "$HOME/.dotnet/dotnet" ]; then
  DOTNET="$(command -v dotnet || echo "$HOME/.dotnet/dotnet")"
  echo "UI: building ui/VidBox.UI"
  export DOTNET_CLI_TELEMETRY_OPTOUT=1 DOTNET_NOLOGO=1
  if "$DOTNET" build "$ROOT/ui/VidBox.UI" -c Debug -v q -nologo -clp:NoSummary >"$OUT/ui-build.log" 2>&1; then
    echo "  ok             ui/VidBox.UI ($(grep -c 'warning' "$OUT/ui-build.log" || true) warning lines)"
  else
    echo "  FAILED         ui/VidBox.UI"
    grep -E "error" "$OUT/ui-build.log" | sed 's/^/      /' | head -30
    fail=1
  fi
else
  echo "UI: skipped (no .NET 10 SDK)"
fi

if [ $fail -ne 0 ]; then echo "Windows check: FAILED (logs in ${OUT#$ROOT/})"; exit 1; fi
echo "Windows check: all passed"
