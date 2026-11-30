// host.h on Cocoa (macOS): an NSView hosting a CAMetalLayer, added as a subview of the NSView Avalonia gives us.
//
// AppKit runs on the main thread (the UI thread), so the view lives there and its events are queued for the
// engine thread, which only renders into the layer (CAMetalLayer may be drawn from any thread). The layer is
// created on the engine thread at start, before there is a view to attach it to.
#include "host.h"
#include "common.h"
#include "keymap_mac.h"

#import <AppKit/AppKit.h>
#import <ApplicationServices/ApplicationServices.h>
#import <QuartzCore/CAMetalLayer.h>
#import <QuartzCore/QuartzCore.h>

#include <atomic>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>

class CocoaHost;

// The view's link to its host. The host can go away on the engine thread while AppKit still delivers events on
// the main thread, so every use takes the lock and checks the pointer.
struct ViewBridge {
  std::mutex mu;
  CocoaHost* host = nullptr;
};

@interface VBVideoView : NSView
- (void)setBridge:(std::shared_ptr<ViewBridge>)bridge;
@property(nonatomic, assign) BOOL hideCursor;
@property(nonatomic, assign) BOOL relative;
@end

namespace {
// Device-specific modifier bits (IOKit's NX_DEVICE*KEYMASK), to tell left from right in flagsChanged.
constexpr NSUInteger kLCtl = 0x00000001, kLShift = 0x00000002, kRShift = 0x00000004, kLCmd = 0x00000008,
                     kRCmd = 0x00000010, kLAlt = 0x00000020, kRAlt = 0x00000040, kRCtl = 0x00002000;

void OnMain(void (^block)(void)) {
  if ([NSThread isMainThread]) block();
  else dispatch_sync(dispatch_get_main_queue(), block);
}
}  // namespace

class CocoaHost : public VideoHost {
 public:
  ~CocoaHost() override { Destroy(); }

  bool Create(std::string* err) override {
    bridge_ = std::make_shared<ViewBridge>();
    bridge_->host = this;
    layer_ = [CAMetalLayer layer];
    if (!layer_) {
      if (err) *err = "Could not create a Metal layer";
      return false;
    }
    layer_.opaque = YES;
    layer_.backgroundColor = CGColorGetConstantColor(kCGColorBlack);
    return true;
  }

  // May run on the engine thread while the main thread waits for it (vb_stop), so nothing here waits for main.
  void Destroy() override {
    if (bridge_) {
      std::lock_guard<std::mutex> l(bridge_->mu);
      bridge_->host = nullptr;
    }
    VBVideoView* v = view_;
    view_ = nil;
    if (v) {
      dispatch_async(dispatch_get_main_queue(), ^{
        [v removeFromSuperview];
        if (v.relative) {
          v.relative = NO;
          CGAssociateMouseAndMouseCursorPosition(true);
          [NSCursor unhide];
        }
      });
    }
    visible_ = false;
    layer_ = nil;
  }

  void* NativeView() override { return (__bridge void*)layer_; }
  void SetInputHandler(InputHandler h) override { onInput_ = std::move(h); }

  void Pump() override {
    std::deque<InputEvent> q;
    {
      std::lock_guard<std::mutex> l(mu_);
      q.swap(events_);
    }
    for (const InputEvent& e : q)
      if (onInput_) onInput_(e);
  }

  void Wait(void*, int ms) override {
    if (ms > 0) {
      std::unique_lock<std::mutex> l(mu_);
      cv_.wait_for(l, std::chrono::milliseconds(ms), [&] { return woken_ || !events_.empty(); });
      woken_ = false;
    }
    Pump();
  }

  bool ClientSize(int* w, int* h) override {
    *w = pixelW_;
    *h = pixelH_;
    return visible_ && *w > 0 && *h > 0;
  }

  bool BeginRelativeMouse() override {
    VBVideoView* v = view_;
    if (!v) return false;
    dispatch_async(dispatch_get_main_queue(), ^{
      v.relative = YES;
      CGAssociateMouseAndMouseCursorPosition(false);
      [NSCursor hide];
    });
    return true;
  }

  void EndRelativeMouse() override {
    VBVideoView* v = view_;
    if (!v) return;
    dispatch_async(dispatch_get_main_queue(), ^{
      if (!v.relative) return;
      v.relative = NO;
      CGAssociateMouseAndMouseCursorPosition(true);
      [NSCursor unhide];
    });
  }

  void SetCursorHidden(bool hidden) override {
    VBVideoView* v = view_;
    if (!v) return;
    dispatch_async(dispatch_get_main_queue(), ^{
      v.hideCursor = hidden;
      [v.window invalidateCursorRectsForView:v];
    });
  }

  double DisplayRefreshHz() override { return refreshHz_; }

  void* Attach(void* parentHandle) override {
    NSView* parent = (__bridge NSView*)parentHandle;
    if (!parent || !layer_) return nullptr;
    __block VBVideoView* v = view_;
    CAMetalLayer* layer = layer_;
    std::shared_ptr<ViewBridge> bridge = bridge_;
    OnMain(^{
      if (!v) {
        v = [[VBVideoView alloc] initWithFrame:parent.bounds];
        [v setBridge:bridge];
        [v setLayer:layer];  // layer-hosting view: we own the layer's contents
        [v setWantsLayer:YES];
        v.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
      }
      v.frame = parent.bounds;
      if (v.superview != parent) [parent addSubview:v];
      v.hidden = NO;
      UpdateGeometry(v);
    });
    view_ = v;
    return (__bridge void*)v;
  }

  void Detach() override {
    VBVideoView* v = view_;
    if (!v) return;
    OnMain(^{
      v.hidden = YES;
      [v removeFromSuperview];
      if (v.relative) {
        v.relative = NO;
        CGAssociateMouseAndMouseCursorPosition(true);
        [NSCursor unhide];
      }
    });
    visible_ = false;
  }

  void Wake() override {
    {
      std::lock_guard<std::mutex> l(mu_);
      woken_ = true;
    }
    cv_.notify_all();
  }

  // ---- main thread (VBVideoView)
  void Post(const InputEvent& e) {
    {
      std::lock_guard<std::mutex> l(mu_);
      events_.push_back(e);
    }
    cv_.notify_all();
  }

  void UpdateGeometry(NSView* v) {
    CGFloat scale = v.window ? v.window.backingScaleFactor : (NSScreen.mainScreen ? NSScreen.mainScreen.backingScaleFactor : 1.0);
    NSSize sz = v.bounds.size;
    int w = int(sz.width * scale + 0.5), h = int(sz.height * scale + 0.5);
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    layer_.contentsScale = scale;
    if (w > 0 && h > 0) layer_.drawableSize = CGSizeMake(w, h);
    [CATransaction commit];
    scale_ = scale;
    pixelW_ = w;
    pixelH_ = h;
    visible_ = v.window != nil && !v.hidden && v.superview != nil;
    NSScreen* screen = v.window.screen ?: NSScreen.mainScreen;
    if (@available(macOS 12.0, *)) {
      NSInteger fps = screen.maximumFramesPerSecond;
      if (fps > 1) refreshHz_ = double(fps);
    }
  }

  double Scale() const { return scale_; }

 private:
  std::shared_ptr<ViewBridge> bridge_;
  CAMetalLayer* layer_ = nil;
  VBVideoView* view_ = nil;
  InputHandler onInput_;
  std::mutex mu_;
  std::condition_variable cv_;
  std::deque<InputEvent> events_;
  bool woken_ = false;
  std::atomic<int> pixelW_{0}, pixelH_{0};
  std::atomic<bool> visible_{false};
  std::atomic<double> scale_{1.0};
  std::atomic<double> refreshHz_{60.0};
};

@implementation VBVideoView {
  std::shared_ptr<ViewBridge> _bridge;
  NSTrackingArea* _tracking;
  NSCursor* _blank;
  NSUInteger _flags;  // last device-specific modifier flags
}

- (void)setBridge:(std::shared_ptr<ViewBridge>)bridge { _bridge = std::move(bridge); }

- (void)geometryChanged {
  std::shared_ptr<ViewBridge> b = _bridge;
  if (!b) return;
  std::lock_guard<std::mutex> l(b->mu);
  if (b->host) b->host->UpdateGeometry(self);
}

- (BOOL)isFlipped { return YES; }  // top-left origin, like the other platforms
- (BOOL)acceptsFirstResponder { return YES; }
- (BOOL)acceptsFirstMouse:(NSEvent*)event { return YES; }

- (void)viewDidMoveToWindow {
  [super viewDidMoveToWindow];
  [[NSNotificationCenter defaultCenter] removeObserver:self];
  if (self.window) {
    [[NSNotificationCenter defaultCenter] addObserver:self selector:@selector(windowLostKey:)
                                                 name:NSWindowDidResignKeyNotification object:self.window];
    [[NSNotificationCenter defaultCenter] addObserver:self selector:@selector(screenChanged:)
                                                 name:NSWindowDidChangeScreenNotification object:self.window];
  }
  [self geometryChanged];
}

- (void)dealloc { [[NSNotificationCenter defaultCenter] removeObserver:self]; }

- (void)setFrameSize:(NSSize)size {
  [super setFrameSize:size];
  [self geometryChanged];
}

- (void)viewDidChangeBackingProperties {
  [super viewDidChangeBackingProperties];
  [self geometryChanged];
}

- (void)viewDidHide {
  [super viewDidHide];
  [self geometryChanged];
}

- (void)viewDidUnhide {
  [super viewDidUnhide];
  [self geometryChanged];
}

- (void)screenChanged:(NSNotification*)n {
  [self geometryChanged];
}

- (void)updateTrackingAreas {
  if (_tracking) [self removeTrackingArea:_tracking];
  _tracking = [[NSTrackingArea alloc]
      initWithRect:NSZeroRect
           options:NSTrackingMouseMoved | NSTrackingActiveInKeyWindow | NSTrackingInVisibleRect |
                   NSTrackingCursorUpdate
             owner:self
          userInfo:nil];
  [self addTrackingArea:_tracking];
  [super updateTrackingAreas];
}

- (NSCursor*)blankCursor {
  if (!_blank) {
    NSImage* img = [[NSImage alloc] initWithSize:NSMakeSize(1, 1)];
    _blank = [[NSCursor alloc] initWithImage:img hotSpot:NSZeroPoint];
  }
  return _blank;
}

- (void)resetCursorRects {
  [self addCursorRect:self.bounds cursor:self.hideCursor ? [self blankCursor] : [NSCursor arrowCursor]];
}

- (void)cursorUpdate:(NSEvent*)event {
  [(self.hideCursor ? [self blankCursor] : [NSCursor arrowCursor]) set];
}

// ---- helpers

- (void)post:(const InputEvent&)e {
  std::shared_ptr<ViewBridge> b = _bridge;
  if (!b) return;
  std::lock_guard<std::mutex> l(b->mu);
  if (b->host) b->host->Post(e);
}

- (void)fillPosition:(InputEvent&)e from:(NSEvent*)event {
  NSPoint p = [self convertPoint:event.locationInWindow fromView:nil];
  double s = self.window ? self.window.backingScaleFactor : 1.0;
  e.x = int(p.x * s);
  e.y = int(p.y * s);
}

- (void)fillModifiers:(InputEvent&)e from:(NSEvent*)event {
  e.ctrl = (event.modifierFlags & NSEventModifierFlagControl) != 0;
  e.alt = (event.modifierFlags & NSEventModifierFlagOption) != 0;
}

- (void)button:(NSEvent*)event index:(int)index down:(BOOL)down {
  if (down && self.window.firstResponder != self) [self.window makeFirstResponder:self];
  InputEvent e;
  e.type = down ? InputEvent::Type::ButtonDown : InputEvent::Type::ButtonUp;
  e.button = index;
  [self fillPosition:e from:event];
  [self post:e];
}

- (void)moved:(NSEvent*)event {
  InputEvent e;
  if (self.relative) {
    e.type = InputEvent::Type::RawMotion;
    e.dx = int(lround(event.deltaX));
    e.dy = int(lround(event.deltaY));
    if (!e.dx && !e.dy) return;
  } else {
    e.type = InputEvent::Type::MouseMove;
    [self fillPosition:e from:event];
  }
  [self post:e];
}

// ---- keyboard

- (void)keyDown:(NSEvent*)event {
  InputEvent e;
  e.type = InputEvent::Type::KeyDown;
  e.code = KeyCodeFromMac(event.keyCode);
  e.repeat = event.isARepeat;
  [self fillModifiers:e from:event];
  [self post:e];
}

- (void)keyUp:(NSEvent*)event {
  InputEvent e;
  e.type = InputEvent::Type::KeyUp;
  e.code = KeyCodeFromMac(event.keyCode);
  [self fillModifiers:e from:event];
  [self post:e];
}

- (void)flagsChanged:(NSEvent*)event {
  NSUInteger flags = event.modifierFlags;
  const char* code = KeyCodeFromMac(event.keyCode);
  if (!code) return;
  InputEvent e;
  e.code = code;
  [self fillModifiers:e from:event];
  if (event.keyCode == 0x39) {  // Caps Lock reports its toggled state: press and release on every change
    e.type = InputEvent::Type::KeyDown;
    [self post:e];
    e.type = InputEvent::Type::KeyUp;
    [self post:e];
    return;
  }
  NSUInteger bit = 0;
  switch (event.keyCode) {
    case 0x3B: bit = kLCtl; break;
    case 0x3E: bit = kRCtl; break;
    case 0x38: bit = kLShift; break;
    case 0x3C: bit = kRShift; break;
    case 0x37: bit = kLCmd; break;
    case 0x36: bit = kRCmd; break;
    case 0x3A: bit = kLAlt; break;
    case 0x3D: bit = kRAlt; break;
    default: return;
  }
  bool down = (flags & bit) != 0;
  if (down == ((_flags & bit) != 0)) {
    // The device bits didn't change (some keyboards don't set them): fall back to the generic flag.
    NSEventModifierFlags generic = (bit == kLCtl || bit == kRCtl) ? NSEventModifierFlagControl
                                 : (bit == kLShift || bit == kRShift) ? NSEventModifierFlagShift
                                 : (bit == kLCmd || bit == kRCmd) ? NSEventModifierFlagCommand
                                 : NSEventModifierFlagOption;
    down = (flags & generic) != 0;
  }
  _flags = flags;
  e.type = down ? InputEvent::Type::KeyDown : InputEvent::Type::KeyUp;
  [self post:e];
}

- (BOOL)resignFirstResponder {
  InputEvent e;
  e.type = InputEvent::Type::FocusLost;
  [self post:e];
  return [super resignFirstResponder];
}

- (void)windowLostKey:(NSNotification*)n {
  InputEvent e;
  e.type = InputEvent::Type::FocusLost;
  [self post:e];
}

// ---- mouse

- (void)mouseDown:(NSEvent*)event { [self button:event index:0 down:YES]; }
- (void)mouseUp:(NSEvent*)event { [self button:event index:0 down:NO]; }
- (void)rightMouseDown:(NSEvent*)event { [self button:event index:1 down:YES]; }
- (void)rightMouseUp:(NSEvent*)event { [self button:event index:1 down:NO]; }
- (void)otherMouseDown:(NSEvent*)event {
  NSInteger n = event.buttonNumber;
  [self button:event index:(n == 2 ? 2 : n == 3 ? 3 : n == 4 ? 4 : 2) down:YES];
}
- (void)otherMouseUp:(NSEvent*)event {
  NSInteger n = event.buttonNumber;
  [self button:event index:(n == 2 ? 2 : n == 3 ? 3 : n == 4 ? 4 : 2) down:NO];
}
- (void)mouseMoved:(NSEvent*)event { [self moved:event]; }
- (void)mouseDragged:(NSEvent*)event { [self moved:event]; }
- (void)rightMouseDragged:(NSEvent*)event { [self moved:event]; }
- (void)otherMouseDragged:(NSEvent*)event { [self moved:event]; }

- (void)scrollWheel:(NSEvent*)event {
  double dx = event.scrollingDeltaX, dy = event.scrollingDeltaY;
  // Trackpads report points (about 10 per wheel notch); wheels report lines.
  double k = event.hasPreciseScrollingDeltas ? 12.0 : 120.0;
  // Natural scrolling inverts the deltas; the KVM wants the device's direction.
  if (event.isDirectionInvertedFromDevice) { dx = -dx; dy = -dy; }
  InputEvent e;
  e.type = InputEvent::Type::Wheel;
  e.wheelX = int(lround(-dx * k));
  e.wheelY = int(lround(dy * k));
  if (!e.wheelX && !e.wheelY) return;
  [self fillPosition:e from:event];
  [self post:e];
}

@end

std::unique_ptr<VideoHost> CreateVideoHost() { return std::make_unique<CocoaHost>(); }
