# VidBox

Native Windows client for the GL.iNet GLKVM and for HDMI capture cards (formerly KVMBox). It replaces the browser and
renders on the GPU, adding frame generation for console play: NVIDIA Video Frame Generation (VFG) on RTX 40/50 GPUs, or
AMD's FRC (the AMF frame rate converter in the Radeon driver) on AMD GPUs. NVIDIA GPUs also get Video Super Resolution
(VSR).

**Platforms.** The full app runs on Windows. The app also builds for Linux (x64, arm64) and macOS (Apple
silicon, Intel), but those builds have no video engine yet: they open, keep settings, and say that the video engine
is not ported. To build them, see [Linux and macOS](#linux-and-macos). The porting plan is in
[docs/PORTING.md](docs/PORTING.md).

## Requirements

### Hardware

Any GPU with Direct3D 11. What you get depends on it:

| GPU | GPU path | Frame generation | Super resolution |
|---|---|---|---|
| NVIDIA RTX 40 (Ada) or RTX 50 (Blackwell) | CUDA | NVIDIA VFG, any output rate | NVIDIA VSR |
| AMD Radeon, with a current Adrenalin driver | D3D11 | AMD FRC, 2x | - |
| Anything else (Intel, older NVIDIA) | D3D11 | - | - |

RTX 40/50 are the GPUs that Video Frame Generation supports, and the only CUDA architectures the build targets
(`sm_89`, `sm_120`). AMD frame generation uses the FRC component of AMD's Advanced Media Framework, which is installed
with the Radeon driver: there is nothing to download. See [AMD frame generation](#amd-frame-generation).

### Tools to install

| Tool | Notes |
|---|---|
| Visual Studio 2022, any edition (Community, Professional, Enterprise or Build Tools) | Workload **Desktop development with C++**, plus the **vcpkg package manager** component. `build.cmd` finds the install with `vswhere`. VS also supplies CMake and Ninja. |
| CUDA Toolkit | 13.x is tested. 12.8 is the minimum (it is the first version with `sm_120`). The installer sets `CUDA_PATH`, which `build.cmd` uses. Needed to build even for AMD GPUs (it installs without an NVIDIA GPU); the engine only uses CUDA at run time on NVIDIA GPUs. |
| [.NET 10 SDK](https://dotnet.microsoft.com/download) | For the app (an [Avalonia](https://avaloniaui.net/) UI). `winget install Microsoft.DotNet.SDK.10`. The NuGet packages are restored on the first build. |

To use a standalone vcpkg instead of the one bundled with VS, set `VCPKG_ROOT` to its folder.

### Files you must download yourself

These are excluded by `.gitignore` (license terms or GitHub's file-size limit), so a fresh clone does not build
until you add them.

#### 1. NVIDIA Video Effects SDK → `sdk\vfx\VideoFX` (optional)

Needed for NVIDIA frame generation and super resolution. Without it (for example when building for an AMD GPU) CMake
prints a warning and builds the engine without them; AMD frame generation doesn't need it.

1. Download the **Windows x64** NVIDIA Video Effects (Maxine VFX) SDK **1.3.0** from NVIDIA
   ([docs and download](https://docs.nvidia.com/maxine/vfx/index.html)). It is under NVIDIA's license and cannot be
   redistributed in this repository.
2. Extract it so that the folder looks like this:

   ```
   sdk\vfx\VideoFX\
     bin\            NVVideoEffects.dll, NVCVImage.dll, ...
     features\       install_feature.ps1
     nvvfx\          include\, src\ (the proxy sources compiled into VidBox)
   ```

3. Install the two features VidBox uses. You need an NGC API key (free NVIDIA NGC account):

   ```powershell
   cd sdk\vfx\VideoFX\features
   $Env:NGC_CLI_API_KEY = "<your-ngc-api-key>"
   Set-ExecutionPolicy Bypass -Scope Process
   .\install_feature.ps1 -features nvvfxvideoframegeneration,nvvfxvideosuperres -version 1.3.0.0
   ```

   This adds `features\nvvfxvideoframegeneration`, `features\nvvfxvideosuperres` (their headers are needed to
   compile) and the TensorRT models in `bin\models` (needed at run time).

   The models are built for the GPU architecture the script detects. On a machine with a different GPU generation,
   run the script again there, or pass `-gpu 89` (RTX 40) or `-gpu 120` (RTX 50).

#### 2. FFmpeg → `third_party\ffmpeg`

Download an FFmpeg 8.1 **LGPL shared** Windows x64 build: `ffmpeg-n8.1-latest-win64-lgpl-shared-8.1` from
[BtbN's FFmpeg-Builds](https://github.com/BtbN/FFmpeg-Builds/releases). Extract it so that `bin`, `include` and
`lib` sit directly in that folder:

```
third_party\ffmpeg\
  bin\       avcodec-62.dll, avutil-60.dll, ...
  include\   libavcodec\, libavutil\, ...
  lib\       avcodec.lib, avutil.lib, ...
```

The DLL major versions (`avcodec-62`, `avutil-60`) must match the 8.1 headers. A different FFmpeg major version
will not work as a drop-in replacement.

#### Created automatically (nothing to download)

- `vcpkg_installed\`: libdatachannel and OpenSSL, built by vcpkg from `vcpkg.json` on the first `build.cmd` run.
- `build\`: CMake/Ninja output. If it was copied from another folder or machine, `build.cmd` detects that and
  reconfigures from scratch.
- `%APPDATA%\VidBox\settings.json` and `*.log`: created by the app at run time.

## Build

From the repository root (in PowerShell, type `.\build.cmd`):

```
build.cmd
```

Output: `build\app\VidBox.exe`, with the engine (`VidBoxCore.dll`) and the FFmpeg DLLs next to it. The build has
two steps: CMake builds the engine into `build\`, then `dotnet publish` builds the app into `build\app\`. The first
build also runs vcpkg to build libdatachannel and OpenSSL (about 7 minutes).

This dev build loads the Video Effects runtime from `sdk\vfx\VideoFX` in your checkout and needs .NET 10 installed,
so it only runs on the machine that built it.

### Distributable build

```
build.cmd --release
```

This builds into `build-release\` (the normal `build\` is left alone) and packages a standalone app as
`dist\VidBox-<version>-win64.zip` (about 1.3 GB, mostly NVIDIA's CUDA/TensorRT runtime). The version comes from
`vcpkg.json`. Users extract the zip and run `VidBox.exe`. Nothing else needs to be installed except a current GPU
driver: NVIDIA for an RTX 40/50 GPU, or AMD Adrenalin, which includes the runtime AMD frame generation uses.

The zip contains:

| Path | Contents |
|---|---|
| `VidBox.exe`, `VidBox.dll`, .NET and Avalonia DLLs | The app, published self-contained, so no .NET install is needed |
| `VidBoxCore.dll` | The engine, built without the SDK fallback path, so it loads the Video Effects runtime only from `vfx\` |
| other `*.dll` | The FFmpeg DLLs the engine uses (found with `dumpbin`) and the Visual C++ runtime (app-local, so no VC++ Redistributable is needed) |
| `vfx\bin`, `vfx\features` | The Video Effects runtime and only the two features VidBox uses, with NVIDIA's license files. Only when the SDK was there at build time; without it the zip is much smaller and has no NVIDIA frame generation or super resolution |
| `licenses\` | FFmpeg (LGPL), nlohmann/json, AMD's AMF headers (MIT), the NuGet packages in the app (Avalonia, SkiaSharp, ...) and the vcpkg packages that are statically linked (libdatachannel, OpenSSL, ...) |

Packaging is done by `scripts\package.ps1`. To check a package, extract it somewhere else and run
`VidBox.exe --selftest`. The log should show `vfx: SDK ... at <that folder>\vfx` and `0 failure(s)`.

Before publishing a zip, check that NVIDIA's license terms (`vfx\license`) allow you to redistribute the Video
Effects runtime with your app. FFmpeg is LGPL and is shipped as unmodified shared DLLs, which keeps it replaceable.

## Linux and macOS

Requirements: CMake 3.24 or later, a C++20 compiler (GCC 11+, Clang 14+ or Xcode 15+), Ninja (optional), and the
[.NET 10 SDK](https://dotnet.microsoft.com/download). You don't need the NVIDIA SDK, FFmpeg or vcpkg for these builds.

```
./build.sh              # build/app/VidBox (needs .NET 10 installed to run)
./build.sh --release    # dist/VidBox-<version>-linux-<arch>.tar.gz, or dist/VidBox-<version>-osx-<arch>.zip (VidBox.app)
./build.sh --release --rid osx-x64   # Intel Mac package, built on an Apple silicon Mac (the engine library is universal)
```

The macOS app is signed ad-hoc only. To give it to other people, sign it with a Developer ID and notarize it.
`.github/workflows/cross-platform.yml` builds all four Linux and macOS packages in CI.

Settings and logs are in `~/.config/VidBox` (Linux) and `~/Library/Application Support/VidBox` (macOS).

### Checking the Windows engine from a Mac

The video engine can't run on a Mac, but its code can be checked there:

```
brew install mingw-w64 glslang       # plus the .NET 10 SDK
scripts/macos-check.sh               # cross-compile the Windows engine, compile its shaders, build the UI
scripts/macos-check.sh ui            # run the UI against a simulated engine
```

The check compiles every Windows engine source for x64 with MinGW-w64 against the real FFmpeg, CUDA and AMF headers
(downloaded once into `build-mac/`) and validates the D3D11 shaders with glslang. It doesn't link or run anything:
`kernels.cu` needs nvcc, and the real build is MSVC (`build.cmd`).

With `VIDBOX_SIMULATE=1` (which `scripts/macos-check.sh ui` sets) the UI talks to a simulated engine
(`ui/VidBox.UI/Native/SimulatedEngine.cs`) that has a session running, so every panel and setting can be worked on
without the hardware, with made-up numbers and no video. `VIDBOX_SIMULATE_GPU=nvidia` (or `intel`) changes the GPU it
pretends to have (default `amd`). It works on Windows too.

## The app and the engine

| Part | What it is |
|---|---|
| `ui\VidBox.UI` → `VidBox.exe` | The app, written with [Avalonia](https://avaloniaui.net/) (.NET 10). Laid out like the VS Code workbench: activity bar, sidebar views, the video in the middle, a performance panel (Ctrl+J) and a status bar |
| `src\` → `VidBoxCore.dll` | The engine: sources, decoding, frame generation, super resolution, pacing, audio, input. The app drives it through a small JSON C API (`src\vidbox_api.h`) |

The engine runs on its own thread and owns the video window (the D3D11 swap chain, paced to the
display), which the app hosts as a native child window. Keyboard and mouse over the video go straight to the engine.
Nothing can be drawn over a native child window, so the sidebar and panel sit beside the video, and notifications
and the full screen exit bar are popups.

To work on the UI alone after one `build.cmd`, run `dotnet run --project ui\VidBox.UI` (it copies the engine from
`build\`).

## Check the GPU features without the KVM

```
build\app\VidBox.exe --selftest
```

Results are written to `%APPDATA%\VidBox\vidbox.log`. On the CUDA path: frame generation and super resolution timings
at 1080p. On the D3D11 path: the colour conversion and repeated-frame shaders checked against known values, then AMD
frame generation (FRC) timings at 1080p, how many frames it returned, and that starting FRC doesn't hold up the video.

## AMD frame generation

On a PC without an NVIDIA RTX GPU, VidBox runs on its D3D11 path (`src/gpu.h`):

| Stage | CUDA path (NVIDIA) | D3D11 path (AMD and others) |
|---|---|---|
| H.264 decode | NVDEC | D3D11VA (`src/decoder.cpp`) |
| Capture card formats, repeated-frame detection | CUDA kernels (`src/kernels.cu`) | the same maths as compute shaders (`src/d3dproc.cpp`) |
| Frame generation | NVIDIA VFG (`src/vfx.cpp`) | AMD FRC through AMF (`src/amdfg.cpp`) |
| Super resolution | NVIDIA VSR | - |

FRC works like a video filter: it keeps the previous frame and returns the one halfway to the next. So where NVIDIA VFG
can fill any refresh rate, AMD FRC doubles the game's frame rate (a 30 fps game is shown at 60 fps), and the Frame
generation panel shows that instead of the output rate choices. Pacing, the jitter buffer, repeated-frame detection and
audio sync are the same as with VFG. Quality maps to FRC's motion search: Performance searches downscaled frames,
Balanced full resolution, Quality adds search levels (also used for anything above 1440p).

The first time frame generation starts on a PC, and again after a driver update, the driver compiles FRC's shaders, which
took about 10 s on a Radeon 8060S. Video keeps playing meanwhile, and the panel shows "Preparing AMD frame generation".
Later starts load them from the driver's shader cache in under 100 ms.

**GPU path** (Settings > GPU, applies after a restart): *Automatic* uses an NVIDIA RTX GPU if there is one, otherwise the
D3D11 path (an AMD GPU first). *D3D11* uses AMD frame generation on a PC that has both. *NVIDIA (CUDA)* refuses to start
without an NVIDIA GPU, like VidBox did before.

The D3D11 path shares one Direct3D 11 device between the engine thread, the media / capture thread and FFmpeg's
decoder; every use of its immediate context holds one lock (`GpuLock` in `src/gpu.h`), which is also passed to FFmpeg.
Commands on one immediate context run in order, so unlike the CUDA path no GPU waits are needed between the pipeline
and the renderer, except to read back the repeated-frame statistics.

## Two modes

Pick the source on the start screen:

- **KVMBox**: the GL.iNet GLKVM over the network (video, audio, keyboard, mouse, power).
- **CCBox**: a local HDMI capture card (UVC / Media Foundation device), with its audio played on the default
  Windows output (Audio panel: input, volume, mute, sync with frame generation). There is no keyboard, mouse or
  power control. Frame generation, super resolution, repeated-frame detection, layouts and the performance panel work the same as in
  KVMBox mode. NV12, YUY2, UYVY, I420 and RGB32 are converted on the GPU. MJPEG is decoded on the CPU. Windows
  converts any other format to NV12. Choose the format and colour range in the Video panel.

Check the capture card without the UI (results go to the log):

```
build\app\VidBox.exe --capture-test
```

## How it works

| Stage | Where |
|---|---|
| Login, stream settings, ATX, paste: GLKVM REST API (`/api/...`) | `src/kvm.cpp` |
| Video: "Direct H.264" websocket `/api/media/ws` | `src/kvm.cpp` |
| Keyboard/mouse: binary HID messages on `/api/ws` | `src/kvm.cpp`, `src/input.cpp` |
| Capture card (CCBox): Media Foundation async source reader | `src/capture.cpp` |
| Capture card audio: WASAPI input -> default output, delayed to match frame generation | `src/audio.cpp` |
| GLKVM audio: audio-only WebRTC session on `/pion/ws` (libdatachannel), Opus decoded by FFmpeg | `src/kvmaudio.cpp`, `src/kvm.cpp` |
| GPU path (CUDA or D3D11) and the image type the stages share | `src/gpu.h`, `src/gpu.cpp` |
| H.264 decode on NVDEC (NV12 to RGBA in CUDA) or D3D11VA (compute shaders) | `src/decoder.cpp`, `src/kernels.cu`, `src/d3dproc.cpp` |
| Repeated-frame detection, cadence timestamps, VSR | `src/pipeline.cpp` |
| Frame generation paced to the monitor's refresh: VFG timesteps or FRC midpoints | `src/core.cpp` (`UpdateVideo`), `src/vfx.cpp`, `src/amdfg.cpp` |
| D3D11 swap chain on the chosen GPU, CUDA/D3D interop | `src/renderer.cpp` |
| Engine thread, video window, C API for the app | `src/vidbox_api.cpp`, `src/core.cpp` |
| UI (Avalonia, VS Code-style workbench) | `ui/VidBox.UI` |

A 30 fps game reaches the KVM as a 60 Hz signal with every frame shown twice. VidBox compares each decoded
frame with the previous distinct one on the GPU and drops the repeats. Each real frame gets a timestamp locked
to the capture cadence. At every refresh, the renderer shows content from one game frame (plus a small jitter
buffer) in the past and asks VFG for the exact in-between moment (AMD FRC: the midpoint). The added latency is about
one game frame (~33 ms at 30 fps) plus the buffer. Turn frame generation off for the lowest latency.

The KVM's self-signed TLS certificate is pinned on first login. The password is sent only after the certificate
matches. If you choose to remember the password, it is stored encrypted with Windows DPAPI under
`%APPDATA%\VidBox\settings.json`.

## Not done yet

- Nothing major. GLKVM audio comes from a separate WebRTC session that runs alongside the Direct H.264 video (the
  web UI itself hides the speaker in Direct mode). Check it with `build\app\VidBox.exe --kvm-audio-test`, which needs
  a remembered password.
