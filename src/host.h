#pragma once
// The engine's video view on one platform: a native child view that the UI hosts in its video area, which the
// renderer draws into and which receives keyboard and mouse input.
//   Windows  platform/win32/host_win32.cpp   child HWND
//   Linux    platform/linux/host_x11.cpp     child X11 window (Xlib, XInput2)
//   macOS    platform/macos/host_cocoa.mm    NSView with a CAMetalLayer
#include "input.h"

#include <functional>
#include <memory>
#include <string>

class VideoHost {
 public:
  // Returns true if the event was used (Windows then skips its default handling).
  using InputHandler = std::function<bool(const InputEvent&)>;
  virtual ~VideoHost() = default;

  // ---- engine thread
  // Creates the (hidden, unparented) view.
  virtual bool Create(std::string* err) = 0;
  virtual void Destroy() = 0;
  // What the renderer draws into: HWND, X11 Window (with NativeDisplay), CAMetalLayer*.
  virtual void* NativeView() = 0;
  virtual void* NativeDisplay() { return nullptr; }
  virtual void SetInputHandler(InputHandler h) = 0;
  // Delivers pending input to the handler and keeps the view sized to its parent.
  virtual void Pump() = 0;
  // Waits up to `ms` for `waitHandle` (a renderer frame-latency handle on Windows, else nullptr), for Wake(), or
  // for input, which is delivered meanwhile.
  virtual void Wait(void* waitHandle, int ms) = 0;
  // Size in pixels. False while detached or hidden.
  virtual bool ClientSize(int* w, int* h) = 0;
  // Keeps sending mouse input here while a button is held, even outside the view (Windows only; implicit elsewhere).
  virtual void SetButtonCapture(bool) {}
  // Hides and confines the cursor and starts RawMotion events. False if the platform refused.
  virtual bool BeginRelativeMouse() = 0;
  virtual void EndRelativeMouse() = 0;
  // Hides the cursor over the view (absolute mouse mode with "show cursor" off).
  virtual void SetCursorHidden(bool hidden) = 0;
  // Refresh rate of the display the view is on, where only the host can tell (macOS); 0 = ask the renderer.
  virtual double DisplayRefreshHz() { return 0; }

  // ---- any thread
  // Makes the view a child of `parent` (HWND, X11 Window, NSView*), sized to it. Returns the view's handle.
  virtual void* Attach(void* parent) = 0;
  virtual void Detach() = 0;
  // Ends a Wait early.
  virtual void Wake() = 0;
};

std::unique_ptr<VideoHost> CreateVideoHost();
