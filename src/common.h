#pragma once
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <string>

// Portable helpers shared by every engine backend. The OS-specific parts (paths, the password store) live in
// src/platform/platform_win32.cpp and src/platform/platform_posix.cpp.

// Monotonic time in seconds.
double NowSec();
void SleepMs(int ms);

// Log to <AppDataDir>/vidbox.log (and the debugger on Windows).
void LogF(const char* fmt, ...);

// Per-user settings/log folder (created on demand):
//   Windows  %APPDATA%\VidBox
//   macOS    ~/Library/Application Support/VidBox
//   Linux    $XDG_CONFIG_HOME/VidBox (default ~/.config/VidBox)
std::filesystem::path AppDataDir();
// Directory containing the executable.
std::filesystem::path ExeDir();
// A path as UTF-8 (std::filesystem's u8string is std::u8string in C++20).
std::string PathUtf8(const std::filesystem::path& p);
std::filesystem::path PathFromUtf8(const std::string& s);

#ifdef _WIN32
std::wstring Widen(const std::string& s);
std::string Narrow(const std::wstring& s);
#endif

// Password store for "remember password" (current-user scope). Returns an opaque base64 string, or "" when the
// platform has no store (yet): then the password simply isn't remembered.
//   Windows  DPAPI
//   macOS    not implemented (Keychain is the plan; see docs/PORTING.md)
//   Linux    not implemented (libsecret is the plan; see docs/PORTING.md)
bool CanProtectStrings();
std::string ProtectString(const std::string& plain);
std::string UnprotectString(const std::string& b64);

std::string Base64Encode(const uint8_t* data, size_t len);
std::string Base64Decode(const std::string& b64);  // "" on malformed input

std::string UrlEncode(const std::string& s);

// memset that the compiler can't drop (for passwords).
void SecureZero(void* p, size_t n);

// Short platform name for logs and the UI: "windows", "macos" or "linux".
const char* PlatformName();

// Exponential moving average helper.
struct Ema {
  double value = 0.0;
  bool init = false;
  void Add(double v, double alpha) {
    if (!init) { value = v; init = true; }
    else value += alpha * (v - value);
  }
};

// Counts events per second over a sliding one-second window.
class RateCounter {
 public:
  void Tick(double now);
  double Rate(double now);
 private:
  double windowStart_ = 0.0;
  int count_ = 0;
  double rate_ = 0.0;
};
