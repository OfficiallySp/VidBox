// macOS and Linux parts of common.h: paths and the (not yet implemented) password store.
#include "common.h"

#include <climits>
#include <cstdlib>
#include <string>

#include <pwd.h>
#include <unistd.h>

#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif

namespace fs = std::filesystem;

static fs::path HomeDir() {
  if (const char* h = std::getenv("HOME"); h && *h) return h;
  if (const passwd* pw = getpwuid(getuid()); pw && pw->pw_dir) return pw->pw_dir;
  return ".";
}

fs::path AppDataDir() {
  static fs::path dir = [] {
    fs::path base;
#ifdef __APPLE__
    base = HomeDir() / "Library" / "Application Support";
#else
    const char* xdg = std::getenv("XDG_CONFIG_HOME");
    base = (xdg && *xdg == '/') ? fs::path(xdg) : HomeDir() / ".config";
#endif
    fs::path d = base / "VidBox";
    std::error_code ec;
    fs::create_directories(d, ec);
    return d;
  }();
  return dir;
}

fs::path ExeDir() {
  std::error_code ec;
#ifdef __APPLE__
  uint32_t size = 0;
  _NSGetExecutablePath(nullptr, &size);
  std::string buf(size, '\0');
  if (_NSGetExecutablePath(buf.data(), &size) != 0) return ".";
  fs::path exe = fs::canonical(buf.c_str(), ec);
  if (ec) exe = buf.c_str();
#else
  fs::path exe = fs::read_symlink("/proc/self/exe", ec);
  if (ec) return ".";
#endif
  return exe.has_parent_path() ? exe.parent_path() : fs::path(".");
}

// TODO(port): macOS Keychain (SecItemAdd/SecItemCopyMatching) and Linux libsecret. Until then the password is never
// written to disk: "Remember password" logs in this session only.
bool CanProtectStrings() { return false; }
std::string ProtectString(const std::string&) { return {}; }
std::string UnprotectString(const std::string&) { return {}; }
