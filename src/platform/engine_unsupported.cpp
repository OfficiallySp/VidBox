// VidBoxCore on platforms whose engine backends are not ported yet (macOS, Linux).
//
// Implements the whole C API in vidbox_api.h so the Avalonia UI runs unchanged: settings load, change and save
// exactly as on Windows, and the state snapshot has the same shape as BuildState() in src/vidbox_api.cpp. Every
// feature that needs a video backend (KVM session, capture card, audio, frame generation, super resolution)
// reports that it is unavailable on this platform instead.
//
// The port replaces this file backend by backend; docs/PORTING.md lists what each one needs.
#define VIDBOX_CORE_EXPORTS
#include "vidbox_api.h"

#include "common.h"
#include "settings.h"

#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include "json.hpp"

using nlohmann::json;

namespace {

std::mutex g_mu;
bool g_started = false;
std::string g_loginError;
std::string g_toast;
double g_toastUntil = 0;
std::vector<json> g_events;

std::string UnsupportedMessage() {
  std::string name = PlatformName();
  std::string os = name == "macos" ? "macOS" : name == "linux" ? "Linux" : "Windows (VIDBOX_ENGINE=unsupported)";
  return "This build of VidBox for " + os +
         " has the app and its settings, but not the video engine yet: KVM sessions, capture cards, audio, frame "
         "generation and super resolution are Windows-only for now.";
}

bool ProtectedSetting(const std::string& key) {
  return key == "password" || key == "rememberPassword" || key == "certPin";
}

void Toast(const std::string& msg) {
  g_toast = msg;
  g_toastUntil = NowSec() + 3.0;
}

json BuildState() {
  const Settings& s = GetSettings();
  json j;
  j["apiVersion"] = VB_API_VERSION;
  j["platform"] = PlatformName();
  j["engineAvailable"] = false;
  j["canRememberPassword"] = CanProtectStrings();
  j["screen"] = "login";
  json st = s.ToJson();
  st.erase("password");
  j["settings"] = st;
  j["passwordSaved"] = s.rememberPassword && !s.passwordProtected.empty();
  j["certPinned"] = !s.certPin.empty();
  j["certPinShort"] = s.certPin.substr(0, 16);
  j["loginError"] = g_loginError;
  j["certMismatch"] = false;
  j["fatalError"] = UnsupportedMessage();
  j["toast"] = NowSec() < g_toastUntil ? g_toast : std::string();
  j["gpu"] = "";
  j["gpuVendor"] = "";
  j["gpuBackend"] = "";
  j["tearingSupported"] = false;
  j["vfxAvailable"] = false;
  j["vfxSdkDir"] = "";
  j["vsrModes"] = json::array();
  j["frameGen"] = {{"provider", ""}, {"available", false}, {"fixedMultiplier", 0},
                   {"status", "Frame generation is not available on this platform yet."}};
  j["hasVideo"] = false;
  j["videoMessage"] = {{"title", ""}, {"lines", json::array()}, {"retry", false}};
  j["start"] = {{"devices", json::array()},  {"devicesScanned", true}, {"formatsLoaded", false},
                {"formats", json::array()},  {"formatsError", ""},     {"selectedFormat", -1},
                {"defaultFormat", ""}};
  j["audio"] = {{"running", false}, {"active", false},  {"input", ""},  {"output", ""},
                {"error", "Audio is not available on this platform yet."},
                {"peak", 0.0},      {"latencyMs", 0.0}, {"silentSec", 0.0},
                {"sampleRate", 0},  {"channels", 0},    {"inputs", json::array()},
                {"inputName", ""},  {"note", ""}};
  // kvm, capture, stats and present are left out: the UI's defaults (nothing running) apply.
  return j;
}

void RunCommand(const json& c) {
  Settings& s = GetSettings();
  std::string cmd = c.value("cmd", "");
  if (cmd == "setSettings") {
    json values = c.value("values", json::object());
    if (!values.is_object()) return;
    json merged = s.ToJson();
    for (auto it = values.begin(); it != values.end(); ++it)
      if (!ProtectedSetting(it.key()) && merged.contains(it.key())) merged[it.key()] = it.value();
    s.FromJson(merged);
    s.Save();
  } else if (cmd == "login" || cmd == "loginSaved") {
    g_loginError = "Connecting to the GLKVM is not available on this platform yet.";
  } else if (cmd == "startCapture") {
    Toast("Capture cards are not available on this platform yet.");
  } else if (cmd == "trustNewCert") {
    s.certPin.clear();
    s.Save();
  } else if (cmd == "forgetPassword") {
    s.rememberPassword = false;
    s.passwordProtected.clear();
    s.Save();
    Toast("Saved password removed");
  } else {
    // logout, refreshDevices, selectDevice, keys, paste, atx, ...: nothing is running, so nothing to do.
  }
}

}  // namespace

VB_API int vb_api_version(void) { return VB_API_VERSION; }

VB_API int vb_start(void) {
  std::lock_guard<std::mutex> l(g_mu);
  if (!g_started) {
    GetSettings().Load();
    g_started = true;
    LogF("api: VidBoxCore on %s: video engine not ported, running settings only", PlatformName());
  }
  return 1;  // the state's fatalError says why; the UI still opens and the API keeps working
}

VB_API void vb_stop(void) {
  std::lock_guard<std::mutex> l(g_mu);
  if (!g_started) return;
  GetSettings().Save();
  g_started = false;
}

// No engine-owned video view yet: the UI keeps its own placeholder.
VB_API vb_native_handle vb_attach(vb_native_handle) { return nullptr; }
VB_API void vb_detach(void) {}

VB_API void vb_command(const char* text) {
  if (!text) return;
  json c = json::parse(text, nullptr, false);
  if (!c.is_object()) return;
  std::lock_guard<std::mutex> l(g_mu);
  if (!g_started) return;
  try { RunCommand(c); } catch (const std::exception& ex) { LogF("api: command failed: %s", ex.what()); }
}

VB_API char* vb_get_state(void) {
  std::string out;
  {
    std::lock_guard<std::mutex> l(g_mu);
    json j = g_started ? BuildState() : json::object();
    j["events"] = g_events;
    g_events.clear();
    out = j.dump(-1, ' ', false, json::error_handler_t::replace);
  }
  char* p = static_cast<char*>(std::malloc(out.size() + 1));
  if (p) std::memcpy(p, out.c_str(), out.size() + 1);
  return p;
}

VB_API void vb_free(char* p) { std::free(p); }

VB_API int vb_run_test(const char* name) {
  std::string test = name ? name : "";
  if (test != "selftest" && test != "capture-test" && test != "kvm-audio-test") return 64;
  LogF("%s: not available on %s (the video engine is Windows-only for now)", test.c_str(), PlatformName());
  return 3;
}
