// Windows parts of common.h: paths, UTF-8/UTF-16 conversion and the DPAPI password store.
#include "common.h"

#include <windows.h>
#include <wincrypt.h>
#include <shlobj.h>

std::wstring Widen(const std::string& s) {
  if (s.empty()) return {};
  int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), nullptr, 0);
  std::wstring w(n, L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), w.data(), n);
  return w;
}

std::string Narrow(const std::wstring& w) {
  if (w.empty()) return {};
  int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), nullptr, 0, nullptr, nullptr);
  std::string s(n, '\0');
  WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), s.data(), n, nullptr, nullptr);
  return s;
}

std::filesystem::path AppDataDir() {
  static std::filesystem::path dir = [] {
    namespace fs = std::filesystem;
    std::error_code ec;
    PWSTR p = nullptr;
    fs::path d;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_RoamingAppData, 0, nullptr, &p))) {
      fs::path base = p;
      CoTaskMemFree(p);
      d = base / L"VidBox";
      fs::create_directories(d, ec);
      // The app used to be called KVMBox: carry its settings (pinned certificate, saved password) over once.
      // Copied rather than moved, so it works even while an old KVMBox.exe is still running.
      fs::path oldSettings = base / L"KVMBox" / L"settings.json";
      fs::path newSettings = d / L"settings.json";
      if (!fs::exists(newSettings, ec) && fs::exists(oldSettings, ec))
        CopyFileW(oldSettings.c_str(), newSettings.c_str(), TRUE);
    } else {
      d = L".\\VidBox";
    }
    fs::create_directories(d, ec);
    return d;
  }();
  return dir;
}

std::filesystem::path ExeDir() {
  wchar_t buf[MAX_PATH];
  DWORD n = GetModuleFileNameW(nullptr, buf, MAX_PATH);
  std::filesystem::path p(std::wstring(buf, n));
  return p.has_parent_path() ? p.parent_path() : std::filesystem::path(L".");
}

bool CanProtectStrings() { return true; }

std::string ProtectString(const std::string& plain) {
  DATA_BLOB in{DWORD(plain.size()), (BYTE*)plain.data()}, out{};
  if (!CryptProtectData(&in, L"VidBox", nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out)) return {};
  std::string r = Base64Encode(out.pbData, out.cbData);
  LocalFree(out.pbData);
  return r;
}

std::string UnprotectString(const std::string& b64) {
  if (b64.empty()) return {};
  std::string raw = Base64Decode(b64);
  if (raw.empty()) return {};
  DATA_BLOB in{DWORD(raw.size()), (BYTE*)raw.data()}, out{};
  if (!CryptUnprotectData(&in, nullptr, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out)) return {};
  std::string r((char*)out.pbData, out.cbData);
  SecureZeroMemory(out.pbData, out.cbData);
  LocalFree(out.pbData);
  return r;
}
