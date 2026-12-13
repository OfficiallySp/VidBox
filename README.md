# VidBox

Native Windows client for the GL.iNet GLKVM and for HDMI capture cards (formerly KVMBox). It replaces the browser and renders on the GPU, adding
NVIDIA Video Frame Generation (VFG) and Video Super Resolution (VSR) for console play, and optionally DLSS 5 Neural
Rendering (NR). On AMD and other GPUs it runs on Direct3D 12 instead, with AMD frame generation (AMF FRC) on Radeon
GPUs.

**Platforms.** Windows is the tested platform. VidBox also builds for Linux (x64, arm64; NVIDIA GPU) and macOS
(Apple silicon, Intel), with the same engine on platform backends. Linux uses OpenGL, V4L2 and NVDEC. macOS uses
Metal, AVFoundation and VideoToolbox, including Apple's frame interpolation and super resolution. Those builds
compile in CI but haven't been run on real hardware yet. See [Linux and macOS](#linux-and-macos) and
[docs/PORTING.md](docs/PORTING.md).

## Requirements

### Hardware

An NVIDIA RTX 40 (Ada) or RTX 50 (Blackwell) GPU with a current driver for NVIDIA frame generation, super resolution
and Neural Rendering. These are the GPUs that Video Frame Generation supports, and the only CUDA architectures the
build targets (`sm_89`, `sm_120`).

Any other Direct3D 12 GPU runs VidBox on the D3D12 path (see [AMD and other GPUs](#amd-and-other-gpus-d3d12-path)):
an AMD Radeon GPU with a current driver adds AMD frame generation.

### Tools to install

| Tool | Notes |
|---|---|
| Visual Studio 2022, any edition (Community, Professional, Enterprise or Build Tools) | Workload **Desktop development with C++**, plus the **vcpkg package manager** component. `build.cmd` finds the install with `vswhere`. VS also supplies CMake and Ninja. |
| CUDA Toolkit | 13.x is tested. 12.8 is the minimum (it is the first version with `sm_120`). The installer sets `CUDA_PATH`, which `build.cmd` uses. |
| [.NET 10 SDK](https://dotnet.microsoft.com/download) | For the app (an [Avalonia](https://avaloniaui.net/) UI). `winget install Microsoft.DotNet.SDK.10`. The NuGet packages are restored on the first build. |

To use a standalone vcpkg instead of the one bundled with VS, set `VCPKG_ROOT` to its folder.

### Files you must download yourself

These are excluded by `.gitignore` (license terms or GitHub's file-size limit), so a fresh clone does not build
until you add them.

#### 1. NVIDIA Video Effects SDK → `sdk\vfx\VideoFX`

Optional: without it the build has no NVIDIA frame generation or super resolution (AMD frame generation needs no SDK).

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

#### 3. NVIDIA NGX SDK → `sdk\ngx` (optional: DLSS 5 Neural Rendering)

Without it VidBox builds normally, just without Neural Rendering (CMake prints `DLSS Neural Rendering: off`).

From NVIDIA's [DLSS SDK](https://github.com/NVIDIA/DLSS) (310.9 or later), copy `include\` and
`lib\Windows_x86_64\x64\nvsdk_ngx_d.lib` so that the folder looks like this:

```
sdk\ngx\
  include\                       nvsdk_ngx.h, nvsdk_ngx_defs.h, ...
  lib\Windows_x86_64\x64\        nvsdk_ngx_d.lib
```

The SDK is under NVIDIA's license, like the Video Effects SDK, so it isn't in this repository. Only the headers and
that one static library are needed: VidBox doesn't ship any NGX DLLs. Each user supplies the Neural Rendering
runtime themselves (see [DLSS 5 Neural Rendering](#dlss-5-neural-rendering)).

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
`vcpkg.json`. Users extract the zip and run `VidBox.exe`. Nothing else needs to be installed except the GPU driver
(NVIDIA on an RTX 40/50 GPU, or AMD: AMD frame generation's runtime comes with the AMD driver).

The zip contains:

| Path | Contents |
|---|---|
| `VidBox.exe`, `VidBox.dll`, .NET and Avalonia DLLs | The app, published self-contained, so no .NET install is needed |
| `VidBoxCore.dll` | The engine, built without the SDK fallback path, so it loads the Video Effects runtime only from `vfx\` |
| other `*.dll` | The FFmpeg DLLs the engine uses (found with `dumpbin`) and the Visual C++ runtime (app-local, so no VC++ Redistributable is needed) |
| `vfx\bin`, `vfx\features` | The Video Effects runtime and only the two features VidBox uses, with NVIDIA's license files |
| `dlss\` | Empty, with a README. Users put their own `nvngx_dlssnr.dll` here to use Neural Rendering; packaging refuses to include it |
| `licenses\` | FFmpeg (LGPL), nlohmann/json, the AMD AMF headers (MIT), the NuGet packages in the app (Avalonia, SkiaSharp, ...) and the vcpkg packages that are statically linked (libdatachannel, OpenSSL, ...) |

Packaging is done by `scripts\package.ps1`. To check a package, extract it somewhere else and run
`VidBox.exe --selftest`. The log should show `vfx: SDK ... at <that folder>\vfx` and `0 failure(s)`.

Before publishing a zip, check that NVIDIA's license terms (`vfx\license`) allow you to redistribute the Video
Effects runtime with your app. FFmpeg is LGPL and is shipped as unmodified shared DLLs, which keeps it replaceable.

## AMD and other GPUs (D3D12 path)

At startup the engine picks one of two GPU paths (Settings → GPU → GPU path; changes apply after a restart):

- **CUDA** (Automatic, on a PC with an NVIDIA GPU that has CUDA): NVDEC, CUDA kernels, NVIDIA frame generation,
  super resolution and Neural Rendering.
- **D3D12** (Automatic, on any other GPU): D3D12VA decoding and the conversion kernels as Direct3D 12 compute
  shaders (`src/platform/win32/gpu_d3d12.cpp`), on the first GPU in high-performance order.

On the D3D12 path, frame generation is AMD's FRC (Advanced Media Framework, the interpolation behind AMD Fluid Motion
Video), loaded from the AMD driver's `amfrt64.dll`. FRC only makes the frame halfway between two real ones, so the
output is 2x the game's frame rate whatever the target. There is no super resolution or Neural Rendering on this
path. On an Intel GPU, or NVIDIA forced onto D3D12, frame generation shows as unavailable.

The D3D12 path has been compile-checked but not yet run on hardware. `VidBox.exe --selftest` checks the conversion
kernels against known values, then frame generation, on whichever path is active.

`scripts/check-windows.sh` checks the Windows engine from Linux or macOS: it compiles every engine source with
MinGW-w64, the embedded HLSL with glslang, and the UI.

## Linux and macOS

```
./build.sh              # build/app/VidBox (needs .NET 10 installed to run)
./build.sh --release    # dist/VidBox-<version>-linux-<arch>.tar.gz, or dist/VidBox-<version>-osx-<arch>.zip (VidBox.app)
```

The first run also builds a minimal LGPL FFmpeg (`scripts/build-ffmpeg.sh`) and, with vcpkg, libdatachannel and
OpenSSL. That takes about 10 minutes and is reused afterwards. The packages to install first are listed in
[docs/PORTING.md](docs/PORTING.md#requirements). Linux needs the CUDA Toolkit 12.8 or later; macOS needs the
Xcode command line tools. `.github/workflows/cross-platform.yml` builds all four Linux and macOS packages in CI.

The macOS app is signed ad-hoc only. To give it to other people, sign it with a Developer ID and notarize it.

Settings and logs are in `~/.config/VidBox` (Linux) and `~/Library/Application Support/VidBox` (macOS).

## The app and the engine

| Part | What it is |
|---|---|
| `ui\VidBox.UI` → `VidBox.exe` | The app, written with [Avalonia](https://avaloniaui.net/) (.NET 10). Laid out like the VS Code workbench: activity bar, sidebar views, the video in the middle, a performance panel (Ctrl+J) and a status bar |
| `src\` → `VidBoxCore.dll` | The engine: sources, decoding, frame generation, super resolution, pacing, audio, input. The app drives it through a small JSON C API (`src\vidbox_api.h`) |

The engine runs on its own thread and owns the video window (the D3D12 swap chain on the NVIDIA GPU, paced to the
display), which the app hosts as a native child window. Keyboard and mouse over the video go straight to the engine.
Nothing can be drawn over a native child window, so the sidebar and panel sit beside the video, and notifications
and the full screen exit bar are popups.

To work on the UI alone after one `build.cmd`, run `dotnet run --project ui\VidBox.UI` (it copies the engine from
`build\`).

## Check the GPU features without the KVM

```
build\app\VidBox.exe --selftest
```

Results are written to `%APPDATA%\VidBox\vidbox.log` (frame generation and super resolution timings at 1080p).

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
| H.264 decode on NVDEC, NV12 to RGBA in CUDA (D3D12 path: D3D12VA, compute shaders) | `src/decoder.cpp`, `src/gpu/kernels.cu`, `src/platform/win32/gpu_d3d12.cpp` |
| Repeated-frame detection, cadence timestamps, VSR | `src/pipeline.cpp` |
| VFG timestep interpolation paced to the monitor's refresh | `src/core.cpp` (`UpdateVideo`) |
| DLSS 5 Neural Rendering (NGX feature 18) on each real frame, after VSR | `src/platform/win32/nr_ngx.cpp`, `src/pipeline.cpp` |
| D3D12 on the RTX GPU, CUDA/D3D12 interop (shared textures and fences); the GPU path is picked here | `src/platform/win32/renderer_d3d12.cpp` |
| AMD frame generation: AMF FRC on its own D3D11 device, frames shared with D3D12 | `src/platform/win32/vfx_amd.cpp` |
| Engine thread, video window, C API for the app | `src/vidbox_api.cpp`, `src/core.cpp` |
| Discord Rich Presence from Xbox Live (OpenXBL for presence and title history, Discord IPC) | `ui/VidBox.UI/Presence/` |
| UI (Avalonia, VS Code-style workbench) | `ui/VidBox.UI` |

A 30 fps game reaches the KVM as a 60 Hz signal with every frame shown twice. VidBox compares each decoded
frame with the previous distinct one on the GPU and drops the repeats. Each real frame gets a timestamp locked
to the capture cadence. At every refresh, the renderer shows content from one game frame (plus a small jitter
buffer) in the past and asks VFG for the exact in-between moment. The added latency is about one game frame
(~33 ms at 30 fps) plus the buffer. Turn frame generation off for the lowest latency.

The KVM's self-signed TLS certificate is pinned on first login. The password is sent only after the certificate
matches. If you choose to remember the password, it is stored encrypted with Windows DPAPI under
`%APPDATA%\VidBox\settings.json`.

## DLSS 5 Neural Rendering

NVIDIA's DLSS Neural Rendering relights each frame and adds material and surface detail. VidBox runs it on every
real game frame after super resolution, at the same resolution, so frame generation interpolates between enhanced
frames. The controls are in the Super resolution panel: style (Natural, Cinematic, Default, experimental),
intensity, lighting, detail, skin detail, an automatic HUD mask, and the model preset.

- **Runtime.** VidBox doesn't include NVIDIA's NR runtime. Put your own `nvngx_dlssnr.dll` in the `dlss` folder
  next to `VidBox.exe` (dev builds: `build\app\dlss\`) and restart VidBox. If the file is missing, the panel shows
  where it looks.
- **How it runs.** Through NVIDIA's public NGX API on VidBox's D3D12 device, under VidBox's own NGX project ID. The
  NVIDIA driver loads the runtime from the `dlss` folder and decides whether the GPU and driver may run it. No
  Streamline and no wrappers. If the driver refuses, the panel shows its reason.
- **Cost** (RTX 5070 Ti, driver 621.24, runtime 310.8): about 5.4 ms per frame at 1080p, 7.5 ms at 1440p and 16 ms at
  4K. With 4K super resolution on, NR runs at 4K.
- **Limitation.** Each frame is processed on its own. The model can use motion vectors to stay stable over time, but
  captured video has none, so none are passed yet. An optical-flow source for them could be added later.
- **Check it.** When the runtime is in place, `VidBox.exe --selftest` also times NR at 1080p, 1440p and 4K.

## Discord presence

VidBox can show what you're playing on your Xbox as your Discord status: the game's name and art, the game's own
status text when it reports one (mode, map), your achievements and gamerscore for it, how long you've been playing,
and optionally VidBox's output resolution and frame rate. Turn it on under Settings → Discord presence. It runs while
VidBox is open, needs the Discord desktop app on the same computer, and works in both modes and on every platform.

- **Xbox data comes from [OpenXBL](https://xbl.io)**, a third-party Xbox Live service. Microsoft doesn't let new apps
  sign in to Xbox Live themselves. Each user signs in at xbl.io with their Microsoft account, creates a personal API
  key on the dashboard, and pastes it into VidBox. The key is saved in `openxbl-key.bin` in the settings folder,
  encrypted for your Windows account (on Linux and macOS readable only by you). "Remove key" deletes it.
- **Rate limits.** OpenXBL's free plan allows 150 requests an hour. VidBox reads the plan's limit from each reply
  and spaces its presence checks to use about 80% of it: every 30 seconds on the free plan, more often on paid ones.
  The game's art and achievements are fetched when the game changes and then every 10 minutes.
- **Discord.** VidBox has its own Discord application ("Xbox", ID in `PresenceSettings.cs`; a public ID, not a
  secret) and talks to the Discord app over its local connection. A fork can create its own application and change
  the constant, or set `discordAppId` in `presence.json`.
- **Name.** The presence's title is "Playing Xbox" by default. Settings → Discord presence → Name replaces "Xbox" with
  your own text, which can include `{game}`, `{device}` and `{gamertag}`. You can also choose whether the member
  list shows the game ("Playing Halo Infinite") or that name. If a Discord client doesn't accept a custom name,
  VidBox falls back to "Xbox".
- `presence.log` in the settings folder records what was sent and any errors.

## Not done yet

- Nothing major. GLKVM audio comes from a separate WebRTC session that runs alongside the Direct H.264 video (the
  web UI itself hides the speaker in Direct mode). Check it with `build\app\VidBox.exe --kvm-audio-test`, which needs
  a remembered password.
