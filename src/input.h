#pragma once
// Keyboard and mouse input over the video, as every platform host (host.h) reports it. App::OnInput (core.cpp)
// turns it into KVM HID messages.

struct InputEvent {
  enum class Type {
    KeyDown,
    KeyUp,
    MouseMove,   // x, y
    ButtonDown,  // button, x, y
    ButtonUp,    // button, x, y
    Wheel,       // wheelX, wheelY, x, y
    RawMotion,   // dx, dy: relative motion while the mouse is captured (BeginRelativeMouse)
    FocusLost,   // the video view or the whole app lost the keyboard: release everything
  };
  Type type = Type::MouseMove;

  // Keys
  const char* code = nullptr;  // W3C KeyboardEvent.code ("KeyA", "Enter", "F11"); nullptr if not forwardable
  bool repeat = false;         // auto-repeat of a key that is already down
  bool ctrl = false;           // modifier state, counting the key this event is about
  bool alt = false;

  // Mouse, in client pixels of the video view (the renderer's pixels)
  int x = 0, y = 0;
  int button = 0;              // 0 left, 1 right, 2 middle, 3 back, 4 forward
  int wheelX = 0, wheelY = 0;  // 120 per wheel notch; wheelY > 0 = away from the user, wheelX > 0 = right
  int dx = 0, dy = 0;
};

// The W3C KeyboardEvent.code names, for the platform key maps.
// Windows: scancode set 1 (platform/win32/keymap_win32.cpp)
// Linux:   evdev codes (platform/linux/keymap_evdev.cpp)
// macOS:   virtual key codes (platform/macos/keymap_mac.cpp)
