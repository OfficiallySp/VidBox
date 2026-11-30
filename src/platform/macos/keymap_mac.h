#pragma once

// Maps a macOS virtual key code (NSEvent.keyCode, kVK_*) to the W3C KeyboardEvent.code name the KVM expects.
// nullptr if not forwardable.
const char* KeyCodeFromMac(unsigned short keyCode);
