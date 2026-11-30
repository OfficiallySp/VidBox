// host.h on X11: a child window on the engine's own Xlib connection, reparented into the window Avalonia gives
// us. Works on X11 and on Wayland desktops through XWayland (which is where Avalonia runs there too).
//
// Input: key and button events from the window; relative mouse uses a pointer grab confined to the window plus
// XInput2 raw motion (falling back to warping the pointer back to the centre when XInput2 is missing).
#include "host.h"
#include "common.h"
#include "keymap_evdev.h"

#include <X11/XKBlib.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/extensions/XInput2.h>
#include <GL/glx.h>

#include <fcntl.h>
#include <poll.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <bitset>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <mutex>

namespace {

// Xlib's default error handler exits the process, and the handler is process-wide (Avalonia has its own). Errors
// on our connection (say, the parent window vanished between two calls) are logged and ignored; everything
// else goes to the handler that was there before.
std::atomic<Display*> g_ourDisplay{nullptr};
XErrorHandler g_prevHandler = nullptr;

int OnXError(Display* d, XErrorEvent* e) {
  if (d == g_ourDisplay.load()) {
    char text[128];
    XGetErrorText(d, e->error_code, text, sizeof(text));
    LogF("x11: error %s (request %d)", text, int(e->request_code));
    return 0;
  }
  return g_prevHandler ? g_prevHandler(d, e) : 0;
}

class X11Host : public VideoHost {
 public:
  ~X11Host() override { Destroy(); }

  bool Create(std::string* err) override {
    XInitThreads();  // the UI thread calls Attach/Detach on this connection too
    dpy_ = XOpenDisplay(nullptr);
    if (!dpy_) {
      if (err) *err = "Can't open the X display. On Wayland, VidBox needs XWayland.";
      return false;
    }
    g_ourDisplay = dpy_;
    static std::once_flag once;
    std::call_once(once, [] { g_prevHandler = XSetErrorHandler(OnXError); });
    int screen = DefaultScreen(dpy_);
    root_ = RootWindow(dpy_, screen);
    int attribs[] = {GLX_RGBA, GLX_DOUBLEBUFFER, GLX_RED_SIZE, 8, GLX_GREEN_SIZE, 8, GLX_BLUE_SIZE, 8, None};
    XVisualInfo* vi = glXChooseVisual(dpy_, screen, attribs);
    if (!vi) {
      if (err) *err = "No OpenGL visual (is the NVIDIA driver's GLX installed?)";
      return false;
    }
    cmap_ = XCreateColormap(dpy_, root_, vi->visual, AllocNone);
    XSetWindowAttributes swa{};
    swa.colormap = cmap_;
    swa.background_pixmap = None;
    swa.event_mask = KeyPressMask | KeyReleaseMask | ButtonPressMask | ButtonReleaseMask | PointerMotionMask |
                     FocusChangeMask | StructureNotifyMask;
    win_ = XCreateWindow(dpy_, root_, 0, 0, 1280, 720, 0, vi->depth, InputOutput, vi->visual,
                         CWColormap | CWEventMask | CWBackPixmap, &swa);
    XFree(vi);
    if (!win_) {
      if (err) *err = "XCreateWindow failed";
      return false;
    }
    w_ = 1280;
    h_ = 720;
    XkbSetDetectableAutoRepeat(dpy_, True, nullptr);  // repeats arrive as presses without releases

    int ev, er;
    if (XQueryExtension(dpy_, "XInputExtension", &xiOpcode_, &ev, &er)) {
      int major = 2, minor = 0;
      if (XIQueryVersion(dpy_, &major, &minor) != Success) xiOpcode_ = -1;
    } else {
      xiOpcode_ = -1;
    }
    static char zero[1] = {0};
    Pixmap px = XCreateBitmapFromData(dpy_, win_, zero, 1, 1);
    XColor black{};
    blank_ = XCreatePixmapCursor(dpy_, px, px, &black, &black, 0, 0);
    XFreePixmap(dpy_, px);

    if (pipe(wake_) != 0) {
      if (err) *err = "pipe failed";
      return false;
    }
    fcntl(wake_[0], F_SETFL, O_NONBLOCK);
    fcntl(wake_[1], F_SETFL, O_NONBLOCK);
    XFlush(dpy_);
    LogF("x11: video window 0x%lx, XInput2 %s", (unsigned long)win_, xiOpcode_ >= 0 ? "yes" : "no");
    return true;
  }

  void Destroy() override {
    if (!dpy_) return;
    if (relative_) EndRelativeMouse();
    if (win_) XDestroyWindow(dpy_, win_);
    if (blank_) XFreeCursor(dpy_, blank_);
    if (cmap_) XFreeColormap(dpy_, cmap_);
    XSync(dpy_, False);
    g_ourDisplay = nullptr;
    XCloseDisplay(dpy_);
    dpy_ = nullptr;
    win_ = 0;
    blank_ = 0;
    cmap_ = 0;
    for (int& fd : wake_) {
      if (fd >= 0) close(fd);
      fd = -1;
    }
  }

  void* NativeView() override { return reinterpret_cast<void*>(uintptr_t(win_)); }
  void* NativeDisplay() override { return dpy_; }
  void SetInputHandler(InputHandler h) override { onInput_ = std::move(h); }

  void Pump() override {
    while (XPending(dpy_)) {
      XEvent e;
      XNextEvent(dpy_, &e);
      Handle(e);
    }
  }

  void Wait(void*, int ms) override {
    XFlush(dpy_);
    if (ms > 0 && !XEventsQueued(dpy_, QueuedAlready)) {
      pollfd p[2] = {{ConnectionNumber(dpy_), POLLIN, 0}, {wake_[0], POLLIN, 0}};
      poll(p, 2, ms);
    }
    char buf[64];
    while (read(wake_[0], buf, sizeof(buf)) > 0) {}
    Pump();
  }

  bool ClientSize(int* w, int* h) override {
    *w = w_;
    *h = h_;
    return mapped_ && parent_ != 0 && *w > 0 && *h > 0;
  }

  bool BeginRelativeMouse() override {
    int r = XGrabPointer(dpy_, win_, False, ButtonPressMask | ButtonReleaseMask | PointerMotionMask, GrabModeAsync,
                         GrabModeAsync, win_, blank_, CurrentTime);
    if (r != GrabSuccess) {
      LogF("x11: pointer grab refused (%d)", r);
      return false;
    }
    if (xiOpcode_ >= 0) {
      unsigned char bits[XIMaskLen(XI_RawMotion)] = {};
      XISetMask(bits, XI_RawMotion);
      XIEventMask m{XIAllMasterDevices, int(sizeof(bits)), bits};
      XISelectEvents(dpy_, root_, &m, 1);
    } else {
      WarpToCentre();
    }
    relative_ = true;
    fracX_ = fracY_ = 0;
    XFlush(dpy_);
    return true;
  }

  void EndRelativeMouse() override {
    if (!relative_) return;
    if (xiOpcode_ >= 0) {
      unsigned char bits[XIMaskLen(XI_RawMotion)] = {};
      XIEventMask m{XIAllMasterDevices, int(sizeof(bits)), bits};
      XISelectEvents(dpy_, root_, &m, 1);
    }
    XUngrabPointer(dpy_, CurrentTime);
    relative_ = false;
    XFlush(dpy_);
  }

  void SetCursorHidden(bool hidden) override {
    if (hidden) XDefineCursor(dpy_, win_, blank_);
    else XUndefineCursor(dpy_, win_);
    XFlush(dpy_);
  }

  void* Attach(void* parentHandle) override {
    Window parent = Window(reinterpret_cast<uintptr_t>(parentHandle));
    if (!dpy_ || !win_ || !parent) return nullptr;
    Window rootRet;
    int x, y;
    unsigned w = 0, h = 0, bw, depth;
    XGetGeometry(dpy_, parent, &rootRet, &x, &y, &w, &h, &bw, &depth);
    XReparentWindow(dpy_, win_, parent, 0, 0);
    if (w && h) XResizeWindow(dpy_, win_, w, h);
    // Follow the parent's size (Avalonia resizes it with the layout).
    XSelectInput(dpy_, parent, StructureNotifyMask);
    XMapWindow(dpy_, win_);
    XFlush(dpy_);
    parent_ = parent;
    return reinterpret_cast<void*>(uintptr_t(win_));
  }

  void Detach() override {
    Window parent = parent_.exchange(0);
    if (!dpy_ || !win_ || !parent) return;
    XSelectInput(dpy_, parent, NoEventMask);
    XUnmapWindow(dpy_, win_);
    XReparentWindow(dpy_, win_, root_, 0, 0);
    XFlush(dpy_);
  }

  void Wake() override {
    if (wake_[1] < 0) return;
    char c = 1;
    ssize_t ignored = write(wake_[1], &c, 1);
    (void)ignored;
  }

 private:
  bool Send(const InputEvent& e) { return onInput_ ? onInput_(e) : false; }

  void WarpToCentre() {
    XWarpPointer(dpy_, None, win_, 0, 0, 0, 0, w_ / 2, h_ / 2);
  }

  static int Button(unsigned b) {
    switch (b) {
      case 1: return 0;  // left
      case 2: return 2;  // middle
      case 3: return 1;  // right
      case 8: return 3;  // back
      case 9: return 4;  // forward
    }
    return -1;
  }

  void Handle(XEvent& e) {
    using T = InputEvent::Type;
    switch (e.type) {
      case ConfigureNotify:
        if (e.xconfigure.window == parent_) {
          XResizeWindow(dpy_, win_, unsigned(std::max(1, e.xconfigure.width)), unsigned(std::max(1, e.xconfigure.height)));
        } else if (e.xconfigure.window == win_) {
          w_ = e.xconfigure.width;
          h_ = e.xconfigure.height;
        }
        break;
      case MapNotify:
        if (e.xmap.window == win_) mapped_ = true;
        break;
      case UnmapNotify:
        if (e.xunmap.window == win_) mapped_ = false;
        break;
      case KeyPress:
      case KeyRelease: {
        unsigned kc = e.xkey.keycode;
        bool down = e.type == KeyPress;
        InputEvent ev;
        ev.type = down ? T::KeyDown : T::KeyUp;
        ev.code = kc >= 8 ? KeyCodeFromEvdev(kc - 8) : nullptr;
        ev.repeat = down && kc < 256 && keysDown_[kc];
        if (kc < 256) keysDown_[kc] = down;
        bool isCtrl = ev.code && strncmp(ev.code, "Control", 7) == 0;
        bool isAlt = ev.code && strncmp(ev.code, "Alt", 3) == 0;
        ev.ctrl = (e.xkey.state & ControlMask) || (down && isCtrl);
        ev.alt = (e.xkey.state & Mod1Mask) || (down && isAlt);
        Send(ev);
        break;
      }
      case ButtonPress:
      case ButtonRelease: {
        unsigned b = e.xbutton.button;
        bool down = e.type == ButtonPress;
        if (down) XSetInputFocus(dpy_, win_, RevertToParent, CurrentTime);  // the keyboard follows the mouse in
        if (b >= 4 && b <= 7) {
          if (!down) break;  // wheel "buttons" come as press/release pairs
          InputEvent ev;
          ev.type = T::Wheel;
          ev.x = e.xbutton.x;
          ev.y = e.xbutton.y;
          if (b == 4) ev.wheelY = 120;
          else if (b == 5) ev.wheelY = -120;
          else if (b == 6) ev.wheelX = -120;
          else ev.wheelX = 120;
          Send(ev);
          break;
        }
        int idx = Button(b);
        if (idx < 0) break;
        InputEvent ev;
        ev.type = down ? T::ButtonDown : T::ButtonUp;
        ev.button = idx;
        ev.x = e.xbutton.x;
        ev.y = e.xbutton.y;
        Send(ev);
        break;
      }
      case MotionNotify: {
        if (relative_ && xiOpcode_ < 0) {
          int dx = e.xmotion.x - w_ / 2, dy = e.xmotion.y - h_ / 2;
          if (dx || dy) {
            InputEvent ev;
            ev.type = T::RawMotion;
            ev.dx = dx;
            ev.dy = dy;
            Send(ev);
            WarpToCentre();
          }
          break;
        }
        InputEvent ev;
        ev.type = T::MouseMove;
        ev.x = e.xmotion.x;
        ev.y = e.xmotion.y;
        Send(ev);
        break;
      }
      case FocusOut:
        if (e.xfocus.detail != NotifyInferior && e.xfocus.mode == NotifyNormal) {
          keysDown_.reset();
          InputEvent ev;
          ev.type = T::FocusLost;
          Send(ev);
        }
        break;
      case GenericEvent:
        if (relative_ && e.xcookie.extension == xiOpcode_ && XGetEventData(dpy_, &e.xcookie)) {
          if (e.xcookie.evtype == XI_RawMotion) {
            auto* re = static_cast<XIRawEvent*>(e.xcookie.data);
            const double* v = re->raw_values;
            double dx = 0, dy = 0;
            for (int i = 0; i < re->valuators.mask_len * 8 && i < 2; ++i) {
              if (!XIMaskIsSet(re->valuators.mask, i)) continue;
              (i == 0 ? dx : dy) = *v++;
            }
            fracX_ += dx;
            fracY_ += dy;
            int ix = int(std::trunc(fracX_)), iy = int(std::trunc(fracY_));
            fracX_ -= ix;
            fracY_ -= iy;
            if (ix || iy) {
              InputEvent ev;
              ev.type = T::RawMotion;
              ev.dx = ix;
              ev.dy = iy;
              Send(ev);
            }
          }
          XFreeEventData(dpy_, &e.xcookie);
        }
        break;
    }
  }

  Display* dpy_ = nullptr;
  Window root_ = 0;
  Window win_ = 0;
  std::atomic<Window> parent_{0};
  Colormap cmap_ = 0;
  Cursor blank_ = 0;
  int wake_[2] = {-1, -1};
  int xiOpcode_ = -1;
  InputHandler onInput_;
  std::atomic<int> w_{0}, h_{0};
  std::atomic<bool> mapped_{false};
  bool relative_ = false;
  double fracX_ = 0, fracY_ = 0;
  std::bitset<256> keysDown_;
};

}  // namespace

std::unique_ptr<VideoHost> CreateVideoHost() { return std::make_unique<X11Host>(); }
