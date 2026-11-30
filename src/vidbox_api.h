// VidBoxCore.dll: the VidBox engine (KVM / capture card sources, hardware decoding, frame generation (NVIDIA VFG or
// AMD FRC), super resolution, audio, input forwarding) behind a small C API, used by the Avalonia UI (ui/VidBox.UI).
//
// Threading: the engine runs on its own thread, which owns the video window and its D3D11 swap chain and paces
// presentation to the display. Every function here may be called from any thread and never waits for a frame.
// Strings are UTF-8 JSON.
//
// Platforms: the full engine (NVDEC + CUDA + NVIDIA VFX, D3D11) is Windows-only for now. On macOS and Linux the
// library builds with src/platform/engine_unsupported.cpp, which implements this same API (settings, state) and
// reports that the video backends are not ported yet. See docs/PORTING.md.
//
//   vb_start()        start the engine (loads settings, opens the GPU). Returns 0 on success.
//   vb_attach(parent) make the video window a child of `parent` and size it to parent's client area.
//                     Returns the video window. Keyboard/mouse input over it goes to the console.
//   vb_detach()       take the video window back out (hidden).
//   vb_command(json)  queue an action, e.g. {"cmd":"login","host":"...","user":"...","password":"...","remember":true}.
//                     See RunCommand in vidbox_api.cpp for the list.
//   vb_get_state()    the latest state snapshot (refreshed ~20x per second) plus any events since the last call.
//                     Free it with vb_free.
//   vb_stop()         stop the engine and save settings. Call before the parent window is destroyed.
//   vb_run_test(name) "selftest", "capture-test" or "kvm-audio-test": runs a check without the UI (results go to
//                     vidbox.log in AppDataDir(), see common.h) and returns its exit code. Not while the engine runs.
#pragma once

// Exports. VidBoxCore is a shared library on every platform: VidBoxCore.dll, libVidBoxCore.so, libVidBoxCore.dylib.
#if defined(_WIN32)
#  ifdef VIDBOX_CORE_EXPORTS
#    define VB_API extern "C" __declspec(dllexport)
#  else
#    define VB_API extern "C" __declspec(dllimport)
#  endif
#else
#  define VB_API extern "C" __attribute__((visibility("default")))
#endif

#define VB_API_VERSION 1

// A native window/view handle: HWND on Windows, an X11 Window (XID) on Linux, an NSView* on macOS.
// Same size and calling convention as the HWND this API used before, so the ABI on Windows is unchanged.
typedef void* vb_native_handle;

VB_API int vb_api_version(void);
VB_API int vb_start(void);
VB_API void vb_stop(void);
VB_API vb_native_handle vb_attach(vb_native_handle parent);
VB_API void vb_detach(void);
VB_API void vb_command(const char* json);
VB_API char* vb_get_state(void);
VB_API void vb_free(char* p);
VB_API int vb_run_test(const char* name);
