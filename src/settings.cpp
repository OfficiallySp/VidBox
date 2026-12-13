#include "settings.h"
#include "common.h"

#include <filesystem>
#include <fstream>
#include <sstream>
#include "json.hpp"

using nlohmann::json;

Settings& GetSettings() {
  static Settings s;
  return s;
}

template <typename T>
static void Get(const json& j, const char* key, T& out) {
  auto it = j.find(key);
  if (it == j.end()) return;
  try { out = it->get<T>(); } catch (...) {}
}

template <typename E>
static void GetEnum(const json& j, const char* key, E& out) {
  int v = int(out);
  Get(j, key, v);
  out = E(v);
}

bool Settings::Load() {
  std::ifstream f(AppDataDir() / "settings.json");
  if (!f) return false;
  json j;
  try { f >> j; } catch (...) { return false; }
  FromJson(j);
  return true;
}

void Settings::FromJson(const json& j) {
  GetEnum(j, "mode", mode);
  Get(j, "captureLink", captureLink);
  Get(j, "captureName", captureName);
  Get(j, "captureSubtype", captureSubtype);
  Get(j, "captureW", captureW);
  Get(j, "captureH", captureH);
  Get(j, "captureFpsNum", captureFpsNum);
  Get(j, "captureFpsDen", captureFpsDen);
  Get(j, "captureRange", captureRange);
  Get(j, "captureAutoStart", captureAutoStart);
  Get(j, "audioEnabled", audioEnabled);
  Get(j, "captureAudioId", captureAudioId);
  Get(j, "audioVolume", audioVolume);
  Get(j, "audioMuted", audioMuted);
  Get(j, "audioSync", audioSync);
  Get(j, "audioOffsetMs", audioOffsetMs);
  Get(j, "host", host);
  Get(j, "user", user);
  Get(j, "rememberPassword", rememberPassword);
  Get(j, "password", passwordProtected);
  Get(j, "certPin", certPin);
  Get(j, "autoConnect", autoConnect);
  Get(j, "quality", quality);
  Get(j, "zeroDelay", zeroDelay);
  Get(j, "vencSmart", vencSmart);
  GetEnum(j, "layout", layout);
  Get(j, "vsync", vsync);
  Get(j, "showStatusBar", showStatusBar);
  Get(j, "showStatsOverlay", showStatsOverlay);
  Get(j, "toolbarCollapsed", toolbarCollapsed);
  GetEnum(j, "gpuPath", gpuPath);
  Get(j, "fgEnabled", fgEnabled);
  GetEnum(j, "fgTarget", fgTarget);
  Get(j, "fgCustomFps", fgCustomFps);
  Get(j, "fgQuality", fgQuality);
  Get(j, "fgBufferMs", fgBufferMs);
  Get(j, "fgAdaptiveBuffer", fgAdaptiveBuffer);
  Get(j, "dupThreshold", dupThreshold);
  Get(j, "dupDetection", dupDetection);
  Get(j, "fgMaxGapMs", fgMaxGapMs);
  Get(j, "srEnabled", srEnabled);
  GetEnum(j, "srTarget", srTarget);
  Get(j, "srMode", srMode);
  Get(j, "nrEnabled", nrEnabled);
  Get(j, "nrStyle", nrStyle);
  Get(j, "nrPreset", nrPreset);
  Get(j, "nrIntensity", nrIntensity);
  Get(j, "nrTone", nrTone);
  Get(j, "nrStructure", nrStructure);
  Get(j, "nrSkin", nrSkin);
  Get(j, "nrAutoMask", nrAutoMask);
  Get(j, "keyboardEnabled", keyboardEnabled);
  Get(j, "mouseEnabled", mouseEnabled);
  Get(j, "scrollRate", scrollRate);
  Get(j, "reverseScroll", reverseScroll);
  Get(j, "relativeSense", relativeSense);
  Get(j, "showCursor", showCursor);
}

json Settings::ToJson() const {
  return {
    {"mode", int(mode)},
    {"captureLink", captureLink}, {"captureName", captureName}, {"captureSubtype", captureSubtype},
    {"captureW", captureW}, {"captureH", captureH}, {"captureFpsNum", captureFpsNum},
    {"captureFpsDen", captureFpsDen}, {"captureRange", captureRange}, {"captureAutoStart", captureAutoStart},
    {"audioEnabled", audioEnabled}, {"captureAudioId", captureAudioId},
    {"audioVolume", audioVolume}, {"audioMuted", audioMuted},
    {"audioSync", audioSync}, {"audioOffsetMs", audioOffsetMs},
    {"host", host}, {"user", user}, {"rememberPassword", rememberPassword},
    {"password", rememberPassword ? passwordProtected : std::string()},
    {"certPin", certPin}, {"autoConnect", autoConnect},
    {"quality", quality}, {"zeroDelay", zeroDelay}, {"vencSmart", vencSmart},
    {"layout", int(layout)}, {"vsync", vsync}, {"showStatusBar", showStatusBar},
    {"showStatsOverlay", showStatsOverlay}, {"toolbarCollapsed", toolbarCollapsed}, {"gpuPath", int(gpuPath)},
    {"fgEnabled", fgEnabled}, {"fgTarget", int(fgTarget)}, {"fgCustomFps", fgCustomFps},
    {"fgQuality", fgQuality}, {"fgBufferMs", fgBufferMs}, {"fgAdaptiveBuffer", fgAdaptiveBuffer},
    {"dupThreshold", dupThreshold}, {"dupDetection", dupDetection}, {"fgMaxGapMs", fgMaxGapMs},
    {"srEnabled", srEnabled}, {"srTarget", int(srTarget)}, {"srMode", srMode},
    {"nrEnabled", nrEnabled}, {"nrStyle", nrStyle}, {"nrPreset", nrPreset}, {"nrIntensity", nrIntensity},
    {"nrTone", nrTone}, {"nrStructure", nrStructure}, {"nrSkin", nrSkin}, {"nrAutoMask", nrAutoMask},
    {"keyboardEnabled", keyboardEnabled}, {"mouseEnabled", mouseEnabled},
    {"scrollRate", scrollRate}, {"reverseScroll", reverseScroll},
    {"relativeSense", relativeSense}, {"showCursor", showCursor},
  };
}

bool Settings::Save() const {
  json j = ToJson();
  std::filesystem::path path = AppDataDir() / "settings.json";
  std::filesystem::path tmp = path;
  tmp += ".tmp";
  {
    std::ofstream f(tmp, std::ios::trunc);
    if (!f) return false;
    f << j.dump(2);
  }
  std::error_code ec;
  std::filesystem::rename(tmp, path, ec);  // replaces an existing file on every platform
  return !ec;
}
