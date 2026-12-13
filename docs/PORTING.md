# VidBox on Windows, Linux and macOS

The engine (`src/`) is one portable core plus a backend per platform. This page lists what each platform uses,
how to build it, and what is still missing or untested.

## Layout

| Part | File(s) | Windows | Linux | macOS |
|---|---|---|---|---|
| C API, engine thread | `vidbox_api.cpp` | shared | shared | shared |
| Sources, pacing, input logic | `core.cpp`, `kvm.cpp`, `kvmaudio.cpp`, `pipeline.cpp`, `decoder.cpp` | shared | shared | shared |
| GPU memory + kernels (`gpu/gpu.h`) | `gpu/gpu_cuda.cpp` + `gpu/kernels.cu`, `platform/win32/gpu_d3d12.cpp`, or `platform/macos/gpu_metal.mm` | CUDA on NVIDIA, else D3D12 compute (picked at startup, `platform/win32/gpu_select.cpp`) | CUDA | Metal compute (shared-memory buffers) |
| H.264 decode | `decoder.cpp` (FFmpeg) | NVDEC (CUDA path), D3D12VA (D3D12 path) | NVDEC | VideoToolbox |
| Video view + input (`host.h`) | `platform/<os>/host_*` | child HWND | child X11 window, XInput2 raw motion | NSView with a CAMetalLayer |
| Renderer (`renderer.h`) | `platform/<os>/renderer_*` | D3D12 (+ CUDA interop on the CUDA path) | OpenGL/GLX + CUDA interop | Metal |
| DLSS Neural Rendering (`nr.h`) | `platform/win32/nr_ngx.cpp`, `nr_none.cpp` | NGX on D3D12, CUDA path (optional SDK) | none | none |
| HTTPS / WebSocket (`net.h`) | `platform/win32/net_winhttp.cpp`, `platform/posix/net_openssl.cpp` | WinHTTP | OpenSSL | OpenSSL |
| Capture card (`capture.h`) | `platform/<os>/capture_*` | Media Foundation | V4L2 | AVFoundation |
| Audio (`audio.h`) | `platform/win32/audio_wasapi.cpp`, `platform/posix/audio_miniaudio.cpp` | WASAPI | miniaudio (PulseAudio/PipeWire, ALSA) | miniaudio (CoreAudio) |
| Frame generation, super resolution (`vfx.h`) | `vfx_select.cpp` picks from `vfx_nvidia.cpp`, `platform/win32/vfx_amd.cpp`; `platform/macos/vfx_apple.mm` | NVIDIA Video Effects (CUDA path, optional SDK); AMD FRC frame generation (D3D12 path, runtime in the AMD driver) | NVIDIA Video Effects if built with the Linux SDK, else none | VideoToolbox frame interpolation (macOS 15.4+), super resolution (macOS 26+) |
| Remembered password | `platform/win32/platform_win32.cpp`, `platform/linux/secret_libsecret.cpp`, `platform/macos/secret_keychain.mm` | DPAPI | Secret Service (libsecret, loaded at run time) | Keychain |
| Key codes → `KeyboardEvent.code` | `platform/<os>/keymap_*` | scan codes | evdev codes | virtual key codes |

Settings and logs: `%APPDATA%\VidBox` (Windows), `~/.config/VidBox` (Linux, or `$XDG_CONFIG_HOME/VidBox`),
`~/Library/Application Support/VidBox` (macOS). A password remembered on one platform can't be read on another:
log in again.

`src/platform/engine_unsupported.cpp` is still available (`./build.sh --unsupported`, or
`-DVIDBOX_ENGINE=unsupported`): the app and its settings without the engine, with no dependencies beyond a compiler.

## Requirements

### Linux

- An NVIDIA GPU with the proprietary driver (NVDEC, CUDA, and OpenGL on that GPU). On a laptop with two GPUs,
  start VidBox with `__NV_PRIME_RENDER_OFFLOAD=1 __GLX_VENDOR_LIBRARY_NAME=nvidia`.
- X11, or Wayland with XWayland (Avalonia and the video window both run on X11).
- To build: CUDA Toolkit 12.8 or later, the .NET 10 SDK, and (Debian/Ubuntu names)
  `cmake ninja-build g++ make nasm pkg-config git curl zip unzip libx11-dev libxi-dev libxrandr-dev libgl-dev libglx-dev mesa-common-dev libsecret-1-dev`.
- Capture cards: your user must be in the `video` group.
- Frame generation and super resolution need NVIDIA's Video Effects SDK for Linux. It must include those
  features. Build with `VIDBOX_NVVFX_DIR=<sdk> ./build.sh`, and put its `lib/` (with the models) in `vfx/` next
  to the app. Without the SDK the build still works, and both features show as unavailable.

### macOS

- macOS 13 or later, on Apple silicon or Intel. Frame generation needs macOS 15.4. Super resolution needs
  macOS 26 and a build made with the macOS 26 SDK.
- To build: the Xcode command line tools, the .NET 10 SDK, and `brew install cmake ninja nasm pkg-config`.
- macOS asks for camera access (the capture card) and microphone access (its audio) the first time they are used.

### Build

```
./build.sh              # build/app/VidBox
./build.sh --release    # dist/VidBox-<version>-linux-<arch>.tar.gz, or dist/VidBox-<version>-osx-<arch>.zip
```

The first run also builds FFmpeg (`scripts/build-ffmpeg.sh`) and vcpkg's libdatachannel and OpenSSL. That takes
about 10 minutes, and the results are reused afterwards. CI (`.github/workflows/cross-platform.yml`) builds and
packages linux-x64, linux-arm64, osx-arm64 and osx-x64.

## Status

The Linux and macOS backends compile in CI. They have **not yet been run against real hardware**: no GLKVM,
capture card or NVIDIA GPU on Linux, and no Mac run. Expect fixes once they are. Areas most likely to need them:

- **Linux video window:** how Avalonia's X11 native control host and our reparented window share sizing, focus
  and the input focus on click.
- **macOS:** the `VTFrameProcessor` APIs (written against the SDK headers), and whether pacing with
  `nextDrawable` is enough on ProMotion displays.
- **Audio latency:** miniaudio's period sizes and devices vs. WASAPI's.

Known gaps:

- **Icon font.** The UI's icons use *Segoe Fluent Icons*, which ships only with Windows and can't be
  redistributed. On Linux and macOS they show as empty boxes. The fix is an open icon font such as Fluent UI
  System Icons (MIT), or vector paths. The glyph codepoints will change.
- **Signing.** The macOS app is signed ad-hoc only. Distribution needs a Developer ID and notarization.
- **Keychain items.** Forgetting the remembered password doesn't delete its Keychain or Secret Service item yet.
