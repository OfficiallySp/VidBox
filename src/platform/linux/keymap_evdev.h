#pragma once

// Maps a Linux evdev key code to the W3C KeyboardEvent.code name the KVM expects. nullptr if not forwardable.
const char* KeyCodeFromEvdev(unsigned code);
