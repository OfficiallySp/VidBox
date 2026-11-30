// Linux evdev key codes (X11 keycode - 8 with the evdev/libinput keyboard driver) -> W3C KeyboardEvent.code.
#include "keymap_evdev.h"

const char* KeyCodeFromEvdev(unsigned code) {
  static const char* const kDigits[] = {"Digit1", "Digit2", "Digit3", "Digit4", "Digit5",
                                        "Digit6", "Digit7", "Digit8", "Digit9", "Digit0"};
  static const char* const kRow1[] = {"KeyQ", "KeyW", "KeyE", "KeyR", "KeyT", "KeyY", "KeyU", "KeyI", "KeyO", "KeyP"};
  static const char* const kRow2[] = {"KeyA", "KeyS", "KeyD", "KeyF", "KeyG", "KeyH", "KeyJ", "KeyK", "KeyL"};
  static const char* const kRow3[] = {"KeyZ", "KeyX", "KeyC", "KeyV", "KeyB", "KeyN", "KeyM"};
  static const char* const kF[] = {"F1", "F2", "F3", "F4", "F5", "F6", "F7", "F8", "F9", "F10"};
  static const char* const kF13[] = {"F13", "F14", "F15", "F16", "F17", "F18",
                                     "F19", "F20", "F21", "F22", "F23", "F24"};
  if (code >= 2 && code <= 11) return kDigits[code - 2];
  if (code >= 16 && code <= 25) return kRow1[code - 16];
  if (code >= 30 && code <= 38) return kRow2[code - 30];
  if (code >= 44 && code <= 50) return kRow3[code - 44];
  if (code >= 59 && code <= 68) return kF[code - 59];
  if (code >= 183 && code <= 194) return kF13[code - 183];
  switch (code) {
    case 1: return "Escape";
    case 12: return "Minus";
    case 13: return "Equal";
    case 14: return "Backspace";
    case 15: return "Tab";
    case 26: return "BracketLeft";
    case 27: return "BracketRight";
    case 28: return "Enter";
    case 29: return "ControlLeft";
    case 39: return "Semicolon";
    case 40: return "Quote";
    case 41: return "Backquote";
    case 42: return "ShiftLeft";
    case 43: return "Backslash";
    case 51: return "Comma";
    case 52: return "Period";
    case 53: return "Slash";
    case 54: return "ShiftRight";
    case 55: return "NumpadMultiply";
    case 56: return "AltLeft";
    case 57: return "Space";
    case 58: return "CapsLock";
    case 69: return "NumLock";
    case 70: return "ScrollLock";
    case 71: return "Numpad7";
    case 72: return "Numpad8";
    case 73: return "Numpad9";
    case 74: return "NumpadSubtract";
    case 75: return "Numpad4";
    case 76: return "Numpad5";
    case 77: return "Numpad6";
    case 78: return "NumpadAdd";
    case 79: return "Numpad1";
    case 80: return "Numpad2";
    case 81: return "Numpad3";
    case 82: return "Numpad0";
    case 83: return "NumpadDecimal";
    case 86: return "IntlBackslash";
    case 87: return "F11";
    case 88: return "F12";
    case 89: return "IntlRo";
    case 92: return "Convert";
    case 93: return "KanaMode";
    case 94: return "NonConvert";
    case 96: return "NumpadEnter";
    case 97: return "ControlRight";
    case 98: return "NumpadDivide";
    case 99: return "PrintScreen";
    case 100: return "AltRight";
    case 102: return "Home";
    case 103: return "ArrowUp";
    case 104: return "PageUp";
    case 105: return "ArrowLeft";
    case 106: return "ArrowRight";
    case 107: return "End";
    case 108: return "ArrowDown";
    case 109: return "PageDown";
    case 110: return "Insert";
    case 111: return "Delete";
    case 113: return "AudioVolumeMute";
    case 114: return "AudioVolumeDown";
    case 115: return "AudioVolumeUp";
    case 117: return "NumpadEqual";
    case 119: return "Pause";
    case 121: return "NumpadComma";
    case 122: return "Lang1";
    case 123: return "Lang2";
    case 124: return "IntlYen";
    case 125: return "MetaLeft";
    case 126: return "MetaRight";
    case 127: return "ContextMenu";
  }
  return nullptr;
}
