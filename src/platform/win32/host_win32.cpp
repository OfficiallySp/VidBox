// host.h on Win32: a child HWND owned by the engine thread, which also pumps its messages.
#include "host.h"
#include "common.h"
#include "keymap_win32.h"

#include <windows.h>
#include <windowsx.h>
#include <objbase.h>

#include <atomic>
#include <cmath>

namespace {

class Win32Host : public VideoHost {
 public:
  bool Create(std::string* err) override {
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    com_ = true;
    threadId_ = GetCurrentThreadId();
    HINSTANCE inst = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc = {sizeof(wc)};
    wc.style = CS_DBLCLKS;
    wc.lpfnWndProc = WndProc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = L"VidBoxVideo";
    RegisterClassExW(&wc);  // fails harmlessly if already registered by an earlier start
    // Hidden until Attach makes it a child of the UI's video area.
    hwnd_ = CreateWindowExW(0, wc.lpszClassName, L"VidBox video", WS_POPUP | WS_CLIPSIBLINGS, 0, 0, 1280, 720,
                            nullptr, nullptr, inst, nullptr);
    if (!hwnd_) {
      if (err) *err = "CreateWindowEx failed";
      return false;
    }
    SetWindowLongPtrW(hwnd_, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
    return true;
  }

  void Destroy() override {
    if (relative_) EndRelativeMouse();
    if (hwnd_) {
      SetWindowLongPtrW(hwnd_, GWLP_USERDATA, 0);
      DestroyWindow(hwnd_);
      hwnd_ = nullptr;
    }
    if (com_) CoUninitialize();
    com_ = false;
  }

  void* NativeView() override { return hwnd_; }
  void SetInputHandler(InputHandler h) override { onInput_ = std::move(h); }

  void Pump() override {
    MSG msg;
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
      TranslateMessage(&msg);
      DispatchMessageW(&msg);
    }
    // Fill the UI's video area (it may resize its host window without telling us).
    HWND parent = GetAncestor(hwnd_, GA_PARENT);
    if (parent && parent != GetDesktopWindow()) {
      RECT pr, cr;
      GetClientRect(parent, &pr);
      GetClientRect(hwnd_, &cr);
      if (pr.right != cr.right || pr.bottom != cr.bottom)
        SetWindowPos(hwnd_, nullptr, 0, 0, pr.right, pr.bottom, SWP_NOZORDER | SWP_NOACTIVATE);
    }
  }

  // Waits for `h` (or `ms`), handling window messages meanwhile so input and cross-thread calls from the UI
  // (SetParent, SetWindowPos) are never held up by the frame wait.
  void Wait(void* waitHandle, int ms) override {
    HANDLE h = static_cast<HANDLE>(waitHandle);
    double until = NowSec() + ms / 1000.0;
    for (;;) {
      if (woken_.exchange(false)) return;
      double left = (until - NowSec()) * 1000.0;
      if (left <= 0) return;
      DWORD r = MsgWaitForMultipleObjectsEx(h ? 1 : 0, h ? &h : nullptr, DWORD(std::ceil(left)), QS_ALLINPUT,
                                            MWMO_INPUTAVAILABLE);
      DWORD msgIndex = h ? WAIT_OBJECT_0 + 1 : WAIT_OBJECT_0;
      if (r != msgIndex) return;  // handle signalled, timeout, or failure
      Pump();
    }
  }

  bool ClientSize(int* w, int* h) override {
    RECT rc;
    GetClientRect(hwnd_, &rc);
    *w = rc.right;
    *h = rc.bottom;
    return IsWindowVisible(hwnd_) && rc.right > 0 && rc.bottom > 0;
  }

  void SetButtonCapture(bool on) override {
    if (on) SetCapture(hwnd_);
    else if (GetCapture() == hwnd_) ReleaseCapture();
  }

  bool BeginRelativeMouse() override {
    RAWINPUTDEVICE rid = {0x01, 0x02, 0, hwnd_};
    if (!RegisterRawInputDevices(&rid, 1, sizeof(rid))) return false;
    RECT rc;
    GetClientRect(hwnd_, &rc);
    MapWindowPoints(hwnd_, nullptr, reinterpret_cast<POINT*>(&rc), 2);
    ClipCursor(&rc);
    relative_ = true;
    SetCursor(nullptr);
    return true;
  }

  void EndRelativeMouse() override {
    if (!relative_) return;
    RAWINPUTDEVICE rid = {0x01, 0x02, RIDEV_REMOVE, nullptr};
    RegisterRawInputDevices(&rid, 1, sizeof(rid));
    ClipCursor(nullptr);
    relative_ = false;
  }

  void SetCursorHidden(bool hidden) override {
    cursorHidden_ = hidden;
    if (hidden) {
      POINT pt;
      GetCursorPos(&pt);
      if (WindowFromPoint(pt) == hwnd_) SetCursor(nullptr);
    }
  }

  void* Attach(void* parentHandle) override {
    HWND parent = static_cast<HWND>(parentHandle);
    HWND v = hwnd_;
    if (!v || !parent) return nullptr;
    LONG_PTR style = GetWindowLongPtrW(v, GWL_STYLE);
    SetWindowLongPtrW(v, GWL_STYLE, (style & ~WS_POPUP) | WS_CHILD | WS_CLIPSIBLINGS);
    SetParent(v, parent);
    RECT rc;
    GetClientRect(parent, &rc);
    SetWindowPos(v, HWND_TOP, 0, 0, rc.right, rc.bottom, SWP_NOACTIVATE | SWP_SHOWWINDOW | SWP_FRAMECHANGED);
    return v;
  }

  void Detach() override {
    HWND v = hwnd_;
    if (!v || !(GetWindowLongPtrW(v, GWL_STYLE) & WS_CHILD)) return;
    ShowWindow(v, SW_HIDE);
    SetParent(v, nullptr);
    LONG_PTR style = GetWindowLongPtrW(v, GWL_STYLE);
    SetWindowLongPtrW(v, GWL_STYLE, (style & ~WS_CHILD) | WS_POPUP);
  }

  void Wake() override {
    woken_ = true;
    if (threadId_) PostThreadMessageW(threadId_, WM_NULL, 0, 0);
  }

 private:
  static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* self = reinterpret_cast<Win32Host*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (self) {
      LRESULT r = 0;
      if (self->Handle(hwnd, msg, wp, lp, &r)) return r;
    }
    switch (msg) {
      case WM_ERASEBKGND:
        return 1;
      case WM_GETDLGCODE:
        return DLGC_WANTALLKEYS;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
  }

  bool Send(const InputEvent& e) { return onInput_ ? onInput_(e) : false; }

  InputEvent Mouse(InputEvent::Type t, LPARAM lp, int button = 0) {
    InputEvent e;
    e.type = t;
    e.x = GET_X_LPARAM(lp);
    e.y = GET_Y_LPARAM(lp);
    e.button = button;
    return e;
  }

  // Returns true if the message was handled (with *result).
  bool Handle(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, LRESULT* result) {
    using T = InputEvent::Type;
    *result = 0;
    switch (msg) {
      case WM_SETCURSOR:
        if (LOWORD(lp) == HTCLIENT && (relative_ || cursorHidden_)) {
          SetCursor(nullptr);
          *result = TRUE;
          return true;
        }
        return false;
      case WM_KEYDOWN: case WM_SYSKEYDOWN: case WM_KEYUP: case WM_SYSKEYUP: {
        InputEvent e;
        bool down = msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN;
        e.type = down ? T::KeyDown : T::KeyUp;
        e.code = KeyCodeFromMessage(wp, lp);
        e.repeat = down && (lp & (1 << 30));
        e.ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
        e.alt = (GetKeyState(VK_MENU) & 0x8000) != 0;
        return Send(e);
      }
      case WM_SYSCOMMAND:
        return (wp & 0xFFF0) == SC_KEYMENU;  // Alt is forwarded to the console, don't open the menu
      case WM_MOUSEMOVE:
        Send(Mouse(T::MouseMove, lp));
        return false;
      case WM_LBUTTONDOWN: case WM_LBUTTONDBLCLK: case WM_RBUTTONDOWN: case WM_RBUTTONDBLCLK:
      case WM_MBUTTONDOWN: case WM_MBUTTONDBLCLK: {
        // A child window doesn't take the keyboard focus on its own; the keyboard should follow the mouse in.
        if (GetFocus() != hwnd) SetFocus(hwnd);
        int b = (msg == WM_LBUTTONDOWN || msg == WM_LBUTTONDBLCLK) ? 0
              : (msg == WM_RBUTTONDOWN || msg == WM_RBUTTONDBLCLK) ? 1 : 2;
        Send(Mouse(T::ButtonDown, lp, b));
        return false;
      }
      case WM_LBUTTONUP: Send(Mouse(T::ButtonUp, lp, 0)); return false;
      case WM_RBUTTONUP: Send(Mouse(T::ButtonUp, lp, 1)); return false;
      case WM_MBUTTONUP: Send(Mouse(T::ButtonUp, lp, 2)); return false;
      case WM_XBUTTONDOWN: case WM_XBUTTONDBLCLK:
        if (GetFocus() != hwnd) SetFocus(hwnd);
        Send(Mouse(T::ButtonDown, lp, GET_XBUTTON_WPARAM(wp) == XBUTTON1 ? 3 : 4));
        *result = TRUE;
        return true;
      case WM_XBUTTONUP:
        Send(Mouse(T::ButtonUp, lp, GET_XBUTTON_WPARAM(wp) == XBUTTON1 ? 3 : 4));
        *result = TRUE;
        return true;
      case WM_MOUSEWHEEL: case WM_MOUSEHWHEEL: {
        POINT pt = {GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};  // screen coordinates
        ScreenToClient(hwnd, &pt);
        InputEvent e;
        e.type = T::Wheel;
        e.x = pt.x;
        e.y = pt.y;
        if (msg == WM_MOUSEWHEEL) e.wheelY = GET_WHEEL_DELTA_WPARAM(wp);
        else e.wheelX = GET_WHEEL_DELTA_WPARAM(wp);
        Send(e);
        return false;
      }
      case WM_INPUT:
        if (relative_) {
          RAWINPUT ri;
          UINT sz = sizeof(ri);
          if (GetRawInputData(reinterpret_cast<HRAWINPUT>(lp), RID_INPUT, &ri, &sz, sizeof(RAWINPUTHEADER)) !=
                  UINT(-1) &&
              ri.header.dwType == RIM_TYPEMOUSE && !(ri.data.mouse.usFlags & MOUSE_MOVE_ABSOLUTE)) {
            InputEvent e;
            e.type = T::RawMotion;
            e.dx = ri.data.mouse.lLastX;
            e.dy = ri.data.mouse.lLastY;
            if (e.dx || e.dy) Send(e);
          }
        }
        return false;
      case WM_ACTIVATEAPP:
        if (!wp) {
          InputEvent e;
          e.type = T::FocusLost;
          Send(e);
        }
        return false;
      case WM_KILLFOCUS: {
        InputEvent e;
        e.type = T::FocusLost;
        Send(e);
        return false;
      }
    }
    return false;
  }

  HWND hwnd_ = nullptr;
  DWORD threadId_ = 0;
  bool com_ = false;
  InputHandler onInput_;
  std::atomic<bool> woken_{false};
  bool relative_ = false;
  bool cursorHidden_ = false;
};

}  // namespace

std::unique_ptr<VideoHost> CreateVideoHost() { return std::make_unique<Win32Host>(); }
