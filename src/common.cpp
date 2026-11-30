// Portable helpers (see common.h). OS-specific parts: src/platform/platform_win32.cpp, platform_posix.cpp.
#include "common.h"

#include <cctype>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <mutex>
#include <thread>

#ifdef _WIN32
#include <windows.h>
#endif

double NowSec() {
  // QueryPerformanceCounter on Windows, CLOCK_MONOTONIC elsewhere. Counted from the clock's epoch (boot), not from
  // the first call: callers use 0 to mean "never".
  return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

std::string PathUtf8(const std::filesystem::path& p) {
  std::u8string s = p.u8string();
  return std::string(s.begin(), s.end());
}

std::filesystem::path PathFromUtf8(const std::string& s) {
  return std::filesystem::path(std::u8string(s.begin(), s.end()));
}

void SleepMs(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

const char* PlatformName() {
#if defined(_WIN32)
  return "windows";
#elif defined(__APPLE__)
  return "macos";
#else
  return "linux";
#endif
}

void LogF(const char* fmt, ...) {
  static std::mutex mu;
  static FILE* f = [] {
#ifdef _WIN32
    return _wfopen((AppDataDir() / L"vidbox.log").c_str(), L"w");
#else
    return std::fopen((AppDataDir() / "vidbox.log").c_str(), "w");
#endif
  }();
  char msg[2048];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(msg, sizeof(msg), fmt, ap);
  va_end(ap);
  char line[2200];
  snprintf(line, sizeof(line), "[%10.3f] %s\n", NowSec(), msg);
  std::lock_guard<std::mutex> lk(mu);
#ifdef _WIN32
  OutputDebugStringA(line);
#endif
  if (f) { fputs(line, f); fflush(f); }
}

std::string Base64Encode(const uint8_t* data, size_t len) {
  static const char* tbl = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  out.reserve((len + 2) / 3 * 4);
  for (size_t i = 0; i < len; i += 3) {
    uint32_t v = uint32_t(data[i]) << 16;
    if (i + 1 < len) v |= uint32_t(data[i + 1]) << 8;
    if (i + 2 < len) v |= uint32_t(data[i + 2]);
    out += tbl[(v >> 18) & 63];
    out += tbl[(v >> 12) & 63];
    out += i + 1 < len ? tbl[(v >> 6) & 63] : '=';
    out += i + 2 < len ? tbl[v & 63] : '=';
  }
  return out;
}

std::string Base64Decode(const std::string& s) {
  auto val = [](char c) -> int {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
  };
  std::string out;
  uint32_t acc = 0;
  int bits = 0;
  for (char c : s) {
    if (c == '=' || c == '\r' || c == '\n' || c == ' ') continue;
    int v = val(c);
    if (v < 0) return {};
    acc = (acc << 6) | uint32_t(v);
    bits += 6;
    if (bits >= 8) {
      bits -= 8;
      out += char((acc >> bits) & 0xFF);
    }
  }
  return out;
}

std::string UrlEncode(const std::string& s) {
  static const char* hex = "0123456789ABCDEF";
  std::string r;
  for (unsigned char c : s) {
    if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') r += char(c);
    else { r += '%'; r += hex[c >> 4]; r += hex[c & 15]; }
  }
  return r;
}

void SecureZero(void* p, size_t n) {
  volatile unsigned char* v = static_cast<volatile unsigned char*>(p);
  while (n--) *v++ = 0;
}

void RateCounter::Tick(double now) {
  if (windowStart_ == 0.0) windowStart_ = now;
  ++count_;
  Rate(now);
}

double RateCounter::Rate(double now) {
  if (windowStart_ == 0.0) return 0.0;
  double el = now - windowStart_;
  if (el >= 1.0) {
    rate_ = count_ / el;
    count_ = 0;
    windowStart_ = now;
  } else if (el > 2.0) {
    rate_ = 0.0;
  }
  return rate_;
}
