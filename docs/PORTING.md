# Porting VidBox to Linux and macOS

VidBox builds and packages on Windows, Linux and macOS. Only Windows has the video engine so far. On Linux and macOS
the app starts, loads and saves settings, and shows a banner saying the video engine is not ported yet.

This page covers what is done, how the code is laid out for the port, and what each backend still needs.

## What is in place

| Area | State |
|---|---|
| Build | `CMakeLists.txt` picks an engine backend with `VIDBOX_ENGINE` (`windows`, or `unsupported` on other platforms). `CMakePresets.json` has `windows`, `linux` and `macos` presets. `build.sh` builds and packages on Linux and macOS, and `build.cmd` is unchanged on Windows. |
| C API | `src/vidbox_api.h` no longer includes `<windows.h>`. Handles are `vb_native_handle` (`void*`): an HWND, an X11 window or an NSView. Exports use `visibility("default")` on GCC/Clang. The ABI is unchanged on Windows, so `VB_API_VERSION` is still 1. |
| Platform layer | `src/common.{h,cpp}` is portable: clock, log, base64, URL encoding, and paths as `std::filesystem::path`. The OS-specific parts are in `src/platform/platform_win32.cpp` (DPAPI, Known Folders) and `src/platform/platform_posix.cpp` (XDG / Application Support, `/proc/self/exe` / `_NSGetExecutablePath`). |
| Portable engine code | `settings.cpp` (std::filesystem). `kvmaudio.cpp` no longer uses CryptoAPI for base64. |
| Stub engine | `src/platform/engine_unsupported.cpp` implements the whole C API. Settings work and the state has the same JSON shape as on Windows. Video, audio and sessions report that they are unavailable. |
| UI | Builds for `win-x64`, `linux-x64`, `linux-arm64`, `osx-arm64` and `osx-x64` (the runtime id defaults to the host's). Loads `VidBoxCore` by its platform name. Log and settings paths come from `Native/Paths.cs`, which mirrors the native `AppDataDir()`. `VideoHost` passes HWND, XID or NSView. The Win32 calls in `MainWindow` (DWM, `GetCursorPos`) run only on Windows. On macOS the window uses the system buttons. |
| Packaging | `scripts/package.sh` builds `VidBox-<ver>-linux-<arch>.tar.gz` (with a `.desktop` file) or `VidBox-<ver>-osx-<arch>.zip` (an ad-hoc signed `VidBox.app`, from `packaging/macos/Info.plist`). |
| GPU paths | `src/gpu.h` picks CUDA (NVIDIA) or D3D11 (any GPU, with AMD AMF frame generation) at run time, and `GpuImage` holds either a CUDA buffer or a D3D11 texture. A Metal path would be a third backend there. |
| CI | `.github/workflows/cross-platform.yml` builds and packages linux-x64, linux-arm64, osx-arm64 and osx-x64 on every push and PR. |

Settings and logs:

| Platform | Folder |
|---|---|
| Windows | `%APPDATA%\VidBox` |
| macOS | `~/Library/Application Support/VidBox` |
| Linux | `$XDG_CONFIG_HOME/VidBox` (default `~/.config/VidBox`) |

## Backend map

Every Windows-only file and what it needs on the other two platforms. "Portable" means the file already builds with
CUDA on Linux, or needs only small changes.

| Windows file (API) | Linux | macOS (no CUDA, no NVIDIA) |
|---|---|---|
| `renderer.cpp` (D3D11 + DXGI swap chain, CUDA–D3D interop, waitable swap chain) | Vulkan swap chain on the X11 child window, with CUDA–Vulkan interop (`cudaImportExternalMemory`). OpenGL with `cudaGraphicsGLRegisterImage` is simpler but paces less precisely. | Metal (`CAMetalLayer` on an NSView). Every GPU step below has to move from CUDA to Metal. |
| `decoder.cpp` (FFmpeg + NVDEC) | Portable: FFmpeg's CUDA hwaccel works the same way. Link against the system FFmpeg or a build like BtbN's, found with pkg-config. | FFmpeg's `videotoolbox` hwaccel, which outputs CVPixelBuffers that Metal can use directly. |
| `kernels.cu` (NV12/YUY2 → RGBA, duplicate-frame detection) | Portable (CUDA). | Rewrite as Metal compute shaders. `d3dproc.cpp` has the same maths as HLSL compute shaders (the D3D11 path), which is closer to Metal than CUDA is. |
| `vfx.cpp` (NVIDIA Video Effects: frame generation, super resolution) | NVIDIA publishes a Linux Video Effects SDK. First check that the frame generation feature exists for Linux. Then replace `SetDllDirectoryA` and `LoadLibraryExA` with `dlopen`, and look for `libVideoFX.so` / `vfx/lib`. | No NVIDIA SDK. Options: MetalFX spatial upscaling for super resolution, and MetalFX frame interpolation (macOS 26+) for frame generation. Otherwise turn both off. |
| `pipeline.cpp` | Portable (CUDA). | Depends on the Metal rewrite of the kernels and decoder. |
| `capture.cpp` (Media Foundation source reader) | V4L2, or FFmpeg's `libavdevice` `v4l2` input. | AVFoundation (`AVCaptureSession`). `Info.plist` already has the camera usage string. |
| `audio.cpp` (WASAPI capture → default output) | One cross-platform library for both platforms, such as miniaudio (single header, PipeWire/PulseAudio/ALSA). | miniaudio (CoreAudio). `Info.plist` already has the microphone usage string. |
| `net.cpp` (WinHTTP: HTTPS, WebSocket, pinning the certificate's SHA-256) | One OpenSSL-based client for all three platforms. OpenSSL already comes in through vcpkg for libdatachannel. Keep the `net.h` interface but drop `HINTERNET`. The certificate pin needs a custom verify callback (SHA-256 of the DER certificate). | Same as Linux. |
| `kvm.cpp` | Mostly portable. Replace `Sleep` with `std::this_thread::sleep_for`, and change `Api(const wchar_t* method)` to `const char*`. | Same as Linux. |
| `kvmaudio.cpp` (libdatachannel, FFmpeg Opus) | Portable once `net.h` is portable. Add the vcpkg triplets `x64-linux` / `arm64-osx`, or use system packages. | Same as Linux. |
| `input.cpp` (Win32 VK → `KeyboardEvent.code`) | Optional: let the UI send keys. Avalonia's `PhysicalKey` names match `KeyboardEvent.code` (`KeyA`, `Enter`, `ControlLeft`). That needs one more `vb_command` (`{"cmd":"key","code":"KeyA","down":true}`), but no native key tables. The video view would then need to pass keyboard focus to Avalonia. | Same as Linux. |
| `core.cpp` (Win32 messages for mouse and keyboard over the video) | The input handlers need a portable event type in place of `HWND/UINT/WPARAM/LPARAM`. | Same as Linux. |
| `vidbox_api.cpp` (engine thread, Win32 message pump, child window) | X11 child window (`XCreateWindow` + `XReparentWindow` under the XID that Avalonia passes). Wayland has no foreign child windows. Avalonia runs through XWayland there, which is enough. | An NSView added as a subview of the NSView that Avalonia passes. AppKit calls must run on the main thread. |
| `common`'s `ProtectString` (DPAPI) | libsecret (Secret Service). `CanProtectStrings()` returns false until then, and the password is not remembered. | Keychain (`SecItemAdd` / `SecItemCopyMatching`). |

A suggested order: `net.cpp`, then `kvm.cpp` / `kvmaudio.cpp`, then the password store. That gives a KVM session
with audio and no video. Then the renderer and `vidbox_api.cpp` (video), then capture and audio. Frame generation
and super resolution come last. At each step, add the ported files to the backend in `CMakeLists.txt` in place of
`engine_unsupported.cpp`.

## UI items

- **Icon font.** `App.axaml` uses *Segoe Fluent Icons / Segoe MDL2 Assets* (`VbIcons`). These fonts ship only with
  Windows and cannot be redistributed, so icons show as empty boxes on Linux and macOS. Change to an open icon font
  with a permissive license (for example Fluent UI System Icons, MIT, which has the same visual style) or to vector
  paths. The glyph codepoints will change.
- **Window frame on Linux.** The window uses client-side decorations (`ExtendClientAreaToDecorationsHint`).
  Check this under GNOME and KDE. If it doesn't work, hide the custom caption buttons on Linux as is done on macOS.
- **Text.** Capture-format hints in `MainViewModel` say "Windows converts …". They need different wording once
  capture is ported.

## Building

```
# Linux (Debian/Ubuntu): sudo apt install cmake ninja-build g++  +  the .NET 10 SDK
# macOS: Xcode command line tools, brew install cmake ninja  +  the .NET 10 SDK
./build.sh              # build/app/VidBox
./build.sh --release    # dist/VidBox-<version>-<rid>.tar.gz or .zip
```

Without a Linux or macOS machine, you can still build and test the `unsupported` backend on Windows:
`cmake -B build-stub -G Ninja -DVIDBOX_ENGINE=unsupported` from a VS developer prompt.
