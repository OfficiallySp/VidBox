// VidBoxCore.dll (Windows engine): runs App (core.cpp) on an engine thread and exposes it through the C API in
// vidbox_api.h. Other platforms build src/platform/engine_unsupported.cpp instead (see docs/PORTING.md).
#define VIDBOX_CORE_EXPORTS
#include "vidbox_api.h"

#include <windows.h>

#include "amdfg.h"
#include "app.h"
#include "common.h"

#include <objbase.h>
#include <timeapi.h>
#include <cuda_runtime.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>

#include "json.hpp"

using nlohmann::json;

namespace {

struct Engine {
  std::thread thread;
  DWORD threadId = 0;
  std::atomic<bool> stop{false};
  std::atomic<HWND> hwnd{nullptr};

  std::mutex startMu;
  std::condition_variable startCv;
  bool started = false;
  int startResult = 0;

  std::mutex cmdMu;
  std::deque<json> cmds;

  std::mutex stateMu;
  std::string state;          // latest snapshot (a JSON object)
  std::vector<json> events;   // since the last vb_get_state
};

std::mutex g_lifeMu;
Engine* g_engine = nullptr;

void PushEvent(Engine* e, json ev) {
  std::lock_guard<std::mutex> l(e->stateMu);
  e->events.push_back(std::move(ev));
}

std::string Dump(const json& j) { return j.dump(-1, ' ', false, json::error_handler_t::replace); }

// ------------------------------------------------------------------ state snapshot

json FormatJson(const CaptureFormat& f) {
  return {{"subtype", f.subtype}, {"width", f.width},   {"height", f.height}, {"fpsNum", f.fpsNum},
          {"fpsDen", f.fpsDen},   {"fps", f.Fps()},     {"label", f.Label()}, {"native", f.Native()}};
}

json FormatsJson(const std::vector<CaptureFormat>& fmts) {
  json a = json::array();
  for (const auto& f : fmts) a.push_back(FormatJson(f));
  return a;
}

// Index of the saved format in `fmts`, or -1 for "Automatic".
int SavedFormatIndex(const std::vector<CaptureFormat>& fmts) {
  const Settings& s = GetSettings();
  if (s.captureSubtype.empty()) return -1;
  for (int i = 0; i < int(fmts.size()); ++i) {
    const CaptureFormat& f = fmts[i];
    if (f.subtype == s.captureSubtype && f.width == s.captureW && f.height == s.captureH &&
        f.fpsNum == s.captureFpsNum && f.fpsDen == s.captureFpsDen)
      return i;
  }
  return -1;
}

json BuildState(App& app) {
  const Settings& s = GetSettings();
  json j;
  j["apiVersion"] = VB_API_VERSION;
  j["platform"] = PlatformName();
  j["engineAvailable"] = true;
  j["canRememberPassword"] = CanProtectStrings();
  j["screen"] = app.screen == Screen::Main ? "main" : app.screen == Screen::Connecting ? "connecting" : "login";
  json st = s.ToJson();
  st.erase("password");  // DPAPI blob: never leaves the engine
  j["settings"] = st;
  j["passwordSaved"] = s.rememberPassword && !s.passwordProtected.empty();
  j["certPinned"] = !s.certPin.empty();
  j["certPinShort"] = s.certPin.substr(0, 16);
  j["loginError"] = app.loginError;
  j["certMismatch"] = app.loginCertMismatch;
  j["fatalError"] = app.fatalError;
  j["toast"] = app.toast;

  j["gpu"] = Narrow(app.renderer.AdapterName());
  unsigned vendor = app.renderer.VendorId();
  j["gpuVendor"] = vendor == 0x10DE ? "nvidia" : vendor == 0x1002 ? "amd" : vendor == 0x8086 ? "intel" : "other";
  j["gpuBackend"] = BackendName(ActiveBackend());  // "cuda" | "d3d11" | "" (no GPU)
  j["tearingSupported"] = app.renderer.TearingSupported();
  // NVIDIA's Video Effects SDK only runs on the CUDA backend.
  bool vfx = UsingCuda() && VfxInitLibrary(nullptr);
  j["vfxAvailable"] = vfx;
  j["vfxSdkDir"] = vfx ? VfxSdkDir() : std::string();
  // Frame generation: NVIDIA VFG (CUDA backend, any rate) or AMD FRC (D3D11 backend, 2x).
  bool amf = UsingD3D11() && AmfInitLibrary();
  j["frameGen"] = {{"provider", UsingCuda() ? "nvidia" : UsingD3D11() ? "amd" : ""},
                   {"available", vfx || amf},
                   {"fixedMultiplier", UsingD3D11() ? 2 : 0},
                   {"status", UsingCuda() ? (vfx ? "NVIDIA Video Effects SDK " + VfxSdkDir() : "NVIDIA Video Effects SDK not found")
                              : UsingD3D11() ? AmfStatus() : std::string()}};
  json modes = json::array();
  for (int i = 0; i < kVsrModeCount; ++i) modes.push_back(kVsrModes[i].name);
  j["vsrModes"] = modes;

  j["hasVideo"] = app.renderer.HasVideo();
  VideoMessage m = app.CurrentVideoMessage();
  j["videoMessage"] = {{"title", m.title}, {"lines", m.lines}, {"retry", m.retry}};

  const KvmStatus& k = app.status;
  bool hasRel = std::find(k.mouseOutputs.begin(), k.mouseOutputs.end(), "usb_rel") != k.mouseOutputs.end();
  j["kvm"] = {{"running", app.kvm.Running()},
              {"eventsConnected", k.eventsConnected},
              {"mediaConnected", k.mediaConnected},
              {"mediaError", k.mediaError},
              {"sourceOnline", k.sourceOnline},
              {"width", k.width},
              {"height", k.height},
              {"capturedFps", k.capturedFps},
              {"h264Bitrate", k.h264Bitrate},
              {"h264Gop", k.h264Gop},
              {"mouseAbsolute", k.mouseAbsolute},
              {"hasRelativeMouse", hasRel},
              {"mouseCaptured", app.relativeCaptured},
              {"capsLock", k.capsLock},
              {"keyboardOnline", k.keyboardOnline},
              {"mouseOnline", k.mouseOnline},
              {"atxEnabled", k.atxEnabled},
              {"atxPowerLed", k.atxPowerLed},
              {"atxHddLed", k.atxHddLed},
              {"audioConnected", k.audioConnected},
              {"audioState", k.audioState},
              {"audioError", k.audioError}};

  const CaptureStatus& cs = app.cstatus;
  j["capture"] = {{"running", cs.running},
                  {"opened", cs.opened},
                  {"signal", cs.signal},
                  {"error", cs.error},
                  {"deviceName", cs.deviceName},
                  {"format", FormatJson(cs.format)},
                  {"outputSubtype", cs.outputSubtype},
                  {"fps", cs.fps},
                  {"formats", FormatsJson(cs.formats)},
                  {"selectedFormat", SavedFormatIndex(cs.formats)}};

  json devs = json::array();
  for (const auto& d : app.captureDevices) devs.push_back({{"name", d.name}, {"link", d.link}});
  bool loaded = app.captureFormatsFor == s.captureLink && !s.captureLink.empty();
  int def = loaded ? CaptureClient::PickDefault(app.captureFormats) : -1;
  j["start"] = {{"devices", devs},
                {"devicesScanned", app.devicesScanned},
                {"formatsLoaded", loaded},
                {"formats", loaded ? FormatsJson(app.captureFormats) : json::array()},
                {"formatsError", app.captureFormatsError},
                {"selectedFormat", loaded ? SavedFormatIndex(app.captureFormats) : -1},
                {"defaultFormat", def >= 0 ? app.captureFormats[def].Label() : std::string()}};

  const AudioStatus& as = app.astatus;
  json ins = json::array();
  for (const auto& d : app.audioInputs) ins.push_back({{"name", d.name}, {"id", d.id}});
  j["audio"] = {{"running", as.running},     {"active", as.active},         {"input", as.input},
                {"output", as.output},       {"error", as.error},           {"peak", as.peak},
                {"latencyMs", as.latencyMs}, {"silentSec", as.silentSec},   {"sampleRate", as.sampleRate},
                {"channels", as.channels},   {"inputs", ins},               {"inputName", app.audioInputName},
                {"note", app.audioNote}};

  const PipelineStats& p = app.stats;
  j["stats"] = {{"kvmFps", p.kvmFps},
                {"uniqueFps", p.uniqueFps},
                {"decodeMs", p.decodeMs},
                {"srMs", p.srMs},
                {"decodedW", p.decodedW},
                {"decodedH", p.decodedH},
                {"outW", p.outW},
                {"outH", p.outH},
                {"hwDecode", p.hwDecode},
                {"decoderName", p.decoderName},
                {"srState", p.srState},
                {"uniqueInterval", p.uniqueInterval},
                {"kvmInterval", p.kvmInterval},
                {"lastDiff", p.lastDiff}};

  const PresentStats& ps = app.pstats;
  j["present"] = {{"outputFps", ps.outputFps},     {"fgMs", ps.fgMs},
                  {"addedLatencyMs", ps.addedLatencyMs}, {"refreshHz", ps.refreshHz},
                  {"multiplier", ps.multiplier},   {"starvations", ps.starvations},
                  {"extraBufferMs", ps.extraBufferMs}, {"fgState", ps.fgState}, {"fgName", ps.fgName}};
  return j;
}

void PublishState(Engine* e, App& app) {
  std::string s = Dump(BuildState(app));
  std::lock_guard<std::mutex> l(e->stateMu);
  e->state = std::move(s);
}

// ------------------------------------------------------------------ commands

// Settings the UI may not change through setSettings (credentials and trust are handled by their own commands).
bool ProtectedSetting(const std::string& key) {
  return key == "password" || key == "rememberPassword" || key == "certPin";
}

void SetSettings(App& app, const json& values) {
  if (!values.is_object()) return;
  Settings& s = GetSettings();
  json before = s.ToJson();
  json merged = before;
  for (auto it = values.begin(); it != values.end(); ++it)
    if (!ProtectedSetting(it.key()) && before.contains(it.key())) merged[it.key()] = it.value();
  s.FromJson(merged);
  json after = s.ToJson();
  auto changed = [&](const char* key) { return before[key] != after[key]; };
  if (before == after) return;
  s.Save();
  if (changed("mode")) app.loginError.clear();
  if (app.kvm.Running()) {
    if (changed("quality")) app.kvm.ApplyStreamQuality(s.quality, s.zeroDelay, s.vencSmart);
    if (changed("zeroDelay")) app.kvm.SetStreamerParam(std::string("zero_delay=") + (s.zeroDelay ? "true" : "false"));
    if (changed("vencSmart")) app.kvm.SetStreamerParam(std::string("venc_mode=") + (s.vencSmart ? "smart" : "normal"));
  }
  if (changed("captureRange")) app.pipeline.SetCaptureColorRange(s.captureRange);
  if (changed("audioEnabled") || changed("captureAudioId")) app.StartAudio();
  if (changed("fgEnabled")) {
    app.pstats.starvations = 0;
    app.shownStep = -2;
  }
  if (changed("mouseEnabled") && !s.mouseEnabled) app.ReleaseAllInput();
  if (changed("gpuBackend")) app.Toast("Restart VidBox to switch the GPU path", 5.0);
}

void CopyField(char* dst, size_t cap, const std::string& v) {
  memset(dst, 0, cap);
  strncpy(dst, v.c_str(), cap - 1);
}

void RunCommand(Engine* e, App& app, const json& c) {
  Settings& s = GetSettings();
  std::string cmd = c.value("cmd", "");
  bool connecting = app.screen == Screen::Connecting;

  if (cmd == "setSettings") {
    SetSettings(app, c.value("values", json::object()));
  } else if (cmd == "login") {  // {host, user, password, remember}
    if (connecting || app.screen == Screen::Main) return;
    CopyField(app.host, sizeof(app.host), c.value("host", ""));
    CopyField(app.user, sizeof(app.user), c.value("user", ""));
    CopyField(app.pass, sizeof(app.pass), c.value("password", ""));
    app.remember = c.value("remember", false);
    app.StartLogin(false);
  } else if (cmd == "loginSaved") {  // with the remembered password
    if (connecting || app.screen == Screen::Main || !s.rememberPassword || s.passwordProtected.empty()) return;
    CopyField(app.host, sizeof(app.host), c.value("host", s.host));
    CopyField(app.user, sizeof(app.user), c.value("user", s.user));
    app.remember = true;
    app.StartLogin(true);
  } else if (cmd == "logout") {  // KVM: log out. Capture card: stop.
    app.Logout();
  } else if (cmd == "trustNewCert") {
    s.certPin.clear();
    s.Save();
    app.loginError = "Saved certificate cleared. Log in again to trust the new one.";
    app.loginCertMismatch = false;
  } else if (cmd == "forgetPassword") {
    s.rememberPassword = false;
    s.passwordProtected.clear();
    s.Save();
    app.remember = false;
    app.Toast("Saved password removed");
  } else if (cmd == "refreshDevices") {
    app.RefreshCaptureDevices();
  } else if (cmd == "selectDevice") {  // {link}
    std::string link = c.value("link", "");
    for (const auto& d : app.captureDevices) {
      if (d.link != link || d.link == s.captureLink) continue;
      s.captureLink = d.link;
      s.captureName = d.name;
      s.captureSubtype.clear();  // formats differ between devices
      s.captureW = s.captureH = 0;
      s.Save();
      app.LoadCaptureFormats();
    }
  } else if (cmd == "setCaptureFormat") {  // {auto:true} or {subtype,width,height,fpsNum,fpsDen}; {restart}
    if (c.value("auto", false)) {
      s.captureSubtype.clear();
      s.captureW = s.captureH = 0;
      s.captureFpsNum = 0;
      s.captureFpsDen = 1;
    } else {
      s.captureSubtype = c.value("subtype", "");
      s.captureW = c.value("width", 0);
      s.captureH = c.value("height", 0);
      s.captureFpsNum = c.value("fpsNum", 0u);
      s.captureFpsDen = c.value("fpsDen", 1u);
    }
    s.Save();
    if (c.value("restart", false)) app.StartCapture();
  } else if (cmd == "startCapture") {
    if (!connecting) app.StartCapture();
  } else if (cmd == "refreshAudio") {
    app.StartAudio();
  } else if (cmd == "keys") {  // {keys:["ControlLeft","AltLeft","Delete"]}: pressed in order, released in reverse
    std::vector<std::string> keys = c.value("keys", std::vector<std::string>());
    for (const auto& k : keys) app.kvm.SendKey(k.c_str(), true);
    Sleep(30);
    for (auto it = keys.rbegin(); it != keys.rend(); ++it) app.kvm.SendKey(it->c_str(), false);
  } else if (cmd == "paste") {  // {text}
    std::string text = c.value("text", "");
    if (!text.empty()) {
      app.kvm.PasteText(text);
      app.Toast("Typing text...");
    }
  } else if (cmd == "atx") {  // {button: "power" | "power_long" | "reset"}
    std::string b = c.value("button", "");
    if (b == "power" || b == "power_long" || b == "reset") app.kvm.AtxClick(b);
  } else if (cmd == "mouseOutput") {  // {output: "usb" | "usb_rel"}
    std::string o = c.value("output", "");
    if (o == "usb" || o == "usb_rel") {
      app.kvm.SetMouseOutput(o);
      if (o == "usb") app.ReleaseMouseCapture();
    }
  } else if (cmd == "customBitrate") {  // {bitrate, gop}
    int br = std::clamp(c.value("bitrate", 5000), 500, 20000);
    int gop = std::clamp(c.value("gop", 60), 15, 120);
    app.customBitrate = br;
    app.customGop = gop;
    app.kvm.SetStreamerParam("h264_bitrate=" + std::to_string(br) + "&h264_gop=" + std::to_string(gop));
  } else if (cmd == "requestKeyframe") {
    app.kvm.RequestKeyframe();
  } else if (cmd == "releaseInput") {
    app.ReleaseAllInput();
  } else {
    LogF("api: unknown command \"%s\"", cmd.c_str());
  }
}

// ------------------------------------------------------------------ engine thread

LRESULT CALLBACK VideoWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
  App* a = reinterpret_cast<App*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
  if (a) {
    if (a->HandleCursor(hwnd, msg, wp, lp)) return TRUE;
    // A child window doesn't take the keyboard focus on its own; the keyboard should follow the mouse into the video.
    if ((msg == WM_LBUTTONDOWN || msg == WM_RBUTTONDOWN || msg == WM_MBUTTONDOWN || msg == WM_XBUTTONDOWN) &&
        GetFocus() != hwnd)
      SetFocus(hwnd);
    LRESULT r = 0;
    if (a->HandleInput(hwnd, msg, wp, lp, &r)) return r;
  }
  switch (msg) {
    case WM_SIZE:
      if (a && a->renderer.Device() && wp != SIZE_MINIMIZED) a->renderer.Resize(LOWORD(lp), HIWORD(lp));
      return 0;
    case WM_ERASEBKGND:
      return 1;
    case WM_GETDLGCODE:
      return DLGC_WANTALLKEYS;
    case WM_KILLFOCUS:
      if (a) a->ReleaseAllInput();
      break;
  }
  return DefWindowProcW(hwnd, msg, wp, lp);
}

void Pump() {
  MSG msg;
  while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
    TranslateMessage(&msg);
    DispatchMessageW(&msg);
  }
}

// Waits for `h` (or `ms`), handling window messages meanwhile so input and cross-thread calls from the UI
// (SetParent, SetWindowPos) are never held up by the frame wait.
void WaitPumping(Engine* e, HANDLE h, DWORD ms) {
  double until = NowSec() + ms / 1000.0;
  for (;;) {
    double left = (until - NowSec()) * 1000.0;
    if (left <= 0 || e->stop) return;
    DWORD r = MsgWaitForMultipleObjectsEx(h ? 1 : 0, h ? &h : nullptr, DWORD(left), QS_ALLINPUT, MWMO_INPUTAVAILABLE);
    DWORD msgIndex = h ? WAIT_OBJECT_0 + 1 : WAIT_OBJECT_0;
    if (r != msgIndex) return;  // handle signalled, timeout, or failure
    Pump();
  }
}

// After Renderer::Init: the render stream (CUDA backend) and the frame generation runtime for the backend.
void InitGpuWork(App& app) {
  if (UsingCuda()) {
    cudaSetDevice(app.renderer.CudaDevice());
    cudaStreamCreate(&app.renderStream);
    if (!VfxInitLibrary(nullptr)) LogF("NVIDIA VFX SDK unavailable: frame generation and super resolution disabled");
  } else {
    // D3D11 backend (AMD, Intel, or NVIDIA without CUDA): AMD frame generation if the AMD runtime is installed.
    if (!AmfInitLibrary()) LogF("%s: frame generation disabled", AmfStatus().c_str());
    LogF("NVIDIA super resolution is not available on the D3D11 backend");
  }
}

void FinishStart(Engine* e, int result) {
  std::lock_guard<std::mutex> l(e->startMu);
  e->started = true;
  e->startResult = result;
  e->startCv.notify_all();
}

void EngineThread(Engine* e) {
  CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
  e->threadId = GetCurrentThreadId();
  Settings& s = GetSettings();

  HINSTANCE inst = GetModuleHandleW(nullptr);
  WNDCLASSEXW wc = {sizeof(wc)};
  wc.style = CS_DBLCLKS;
  wc.lpfnWndProc = VideoWndProc;
  wc.hInstance = inst;
  wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
  wc.lpszClassName = L"VidBoxVideo";
  RegisterClassExW(&wc);  // fails harmlessly if already registered by an earlier vb_start
  // Hidden until vb_attach makes it a child of the UI's video area.
  HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"VidBox video", WS_POPUP | WS_CLIPSIBLINGS, 0, 0, 1280, 720,
                              nullptr, nullptr, inst, nullptr);

  auto app = std::make_unique<App>();
  app->hwnd = hwnd;
  app->onToggleFullscreen = [e]() { PushEvent(e, {{"type", "toggleFullscreen"}}); };
  std::string err;
  if (!hwnd || !app->renderer.Init(hwnd, &err)) {
    app->fatalError = hwnd ? err : "Could not create the video window";
    LogF("api: start failed: %s", app->fatalError.c_str());
    PublishState(e, *app);
    FinishStart(e, 1);
    if (hwnd) DestroyWindow(hwnd);
    CoUninitialize();
    return;
  }
  SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(app.get()));
  e->hwnd = hwnd;
  InitGpuWork(*app);
  if (app->pipeline.Init(app->renderer.CudaDevice(), &err)) app->pipelineReady = true;
  else app->fatalError = "Video decoder failed to start: " + err;

  CopyField(app->host, sizeof(app->host), s.host);
  CopyField(app->user, sizeof(app->user), s.user);
  app->remember = s.rememberPassword;
  if (s.mode == SourceMode::Capture) {
    if (s.captureAutoStart && !s.captureLink.empty()) app->StartCapture();
  } else if (s.autoConnect && s.rememberPassword && !s.passwordProtected.empty()) {
    app->StartLogin(true);
  }
  PublishState(e, *app);
  FinishStart(e, 0);
  LogF("api: engine started");

  double lastState = 0;
  while (!e->stop) {
    Pump();

    std::deque<json> cmds;
    {
      std::lock_guard<std::mutex> l(e->cmdMu);
      cmds.swap(e->cmds);
    }
    for (const json& c : cmds) {
      try { RunCommand(e, *app, c); } catch (const std::exception& ex) { LogF("api: command failed: %s", ex.what()); }
    }

    // The start screen's capture card lists.
    if (app->screen == Screen::Login && app->CaptureMode()) {
      if (!app->devicesScanned) app->RefreshCaptureDevices();
      bool loaded = app->captureFormatsFor == s.captureLink && !s.captureLink.empty();
      if (!loaded && !app->formatTask.valid()) app->LoadCaptureFormats();
    }

    // Fill the UI's video area (it may resize its host window without telling us).
    HWND parent = GetAncestor(hwnd, GA_PARENT);
    if (parent && parent != GetDesktopWindow()) {
      RECT pr, cr;
      GetClientRect(parent, &pr);
      GetClientRect(hwnd, &cr);
      if (pr.right != cr.right || pr.bottom != cr.bottom)
        SetWindowPos(hwnd, nullptr, 0, 0, pr.right, pr.bottom, SWP_NOZORDER | SWP_NOACTIVATE);
    }
    RECT rc;
    GetClientRect(hwnd, &rc);
    bool visible = IsWindowVisible(hwnd) && rc.right > 0 && rc.bottom > 0;

    if (visible) WaitPumping(e, app->renderer.FrameWaitHandle(), 100);
    else WaitPumping(e, nullptr, 10);
    if (e->stop) break;

    app->Tick();

    if (visible) {
      app->LayoutVideo(float(rc.right), float(rc.bottom));
      app->renderer.BeginFrame(0.0f, 0.0f, 0.0f);
      if (app->screen == Screen::Main)
        app->renderer.DrawVideo(app->videoX0, app->videoY0, app->videoX1, app->videoY1);
      HRESULT hr = app->renderer.Present(s.fgEnabled || s.vsync);
      if (hr == DXGI_STATUS_OCCLUDED) WaitPumping(e, nullptr, 10);  // minimized or covered: don't spin
    }

    double now = NowSec();
    if (now - lastState >= 0.05) {
      lastState = now;
      PublishState(e, *app);
    }
  }

  LogF("api: engine stopping");
  e->hwnd = nullptr;
  app->Shutdown();
  s.Save();
  SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
  app->renderer.Shutdown();
  DestroyWindow(hwnd);
  app.reset();
  CoUninitialize();
}

}  // namespace

// ------------------------------------------------------------------ exports

VB_API int vb_api_version(void) { return VB_API_VERSION; }

VB_API int vb_start(void) {
  std::unique_lock<std::mutex> life(g_lifeMu);
  if (g_engine) return g_engine->startResult;
  timeBeginPeriod(1);
  GetSettings().Load();
  Engine* e = new Engine();
  g_engine = e;
  e->thread = std::thread(EngineThread, e);
  std::unique_lock<std::mutex> l(e->startMu);
  e->startCv.wait(l, [e] { return e->started; });
  return e->startResult;
}

VB_API void vb_stop(void) {
  std::lock_guard<std::mutex> life(g_lifeMu);
  Engine* e = g_engine;
  if (!e) return;
  vb_detach();
  e->stop = true;
  if (e->threadId) PostThreadMessageW(e->threadId, WM_NULL, 0, 0);
  if (e->thread.joinable()) e->thread.join();
  g_engine = nullptr;
  delete e;
  timeEndPeriod(1);
}

VB_API vb_native_handle vb_attach(vb_native_handle parentHandle) {
  HWND parent = static_cast<HWND>(parentHandle);
  Engine* e = g_engine;
  HWND v = e ? e->hwnd.load() : nullptr;
  if (!v || !parent) return nullptr;
  LONG_PTR style = GetWindowLongPtrW(v, GWL_STYLE);
  SetWindowLongPtrW(v, GWL_STYLE, (style & ~WS_POPUP) | WS_CHILD | WS_CLIPSIBLINGS);
  SetParent(v, parent);
  RECT rc;
  GetClientRect(parent, &rc);
  SetWindowPos(v, HWND_TOP, 0, 0, rc.right, rc.bottom, SWP_NOACTIVATE | SWP_SHOWWINDOW | SWP_FRAMECHANGED);
  return v;
}

VB_API void vb_detach(void) {
  Engine* e = g_engine;
  HWND v = e ? e->hwnd.load() : nullptr;
  if (!v || !(GetWindowLongPtrW(v, GWL_STYLE) & WS_CHILD)) return;
  ShowWindow(v, SW_HIDE);
  SetParent(v, nullptr);
  LONG_PTR style = GetWindowLongPtrW(v, GWL_STYLE);
  SetWindowLongPtrW(v, GWL_STYLE, (style & ~WS_CHILD) | WS_POPUP);
}

VB_API void vb_command(const char* text) {
  Engine* e = g_engine;
  if (!e || !text) return;
  json c = json::parse(text, nullptr, false);
  if (!c.is_object()) {
    LogF("api: ignoring malformed command");
    return;
  }
  {
    std::lock_guard<std::mutex> l(e->cmdMu);
    e->cmds.push_back(std::move(c));
  }
  if (e->threadId) PostThreadMessageW(e->threadId, WM_NULL, 0, 0);  // wake the engine if it's idle
}

VB_API char* vb_get_state(void) {
  Engine* e = g_engine;
  std::string out;
  if (e) {
    std::lock_guard<std::mutex> l(e->stateMu);
    // {"events":[...], <snapshot fields>}
    std::string events = "[";
    for (size_t i = 0; i < e->events.size(); ++i) events += (i ? "," : "") + Dump(e->events[i]);
    events += "]";
    e->events.clear();
    if (e->state.size() > 2) out = "{\"events\":" + events + "," + e->state.substr(1);
    else out = "{\"events\":" + events + "}";
  } else {
    out = "{\"events\":[]}";
  }
  char* p = static_cast<char*>(CoTaskMemAlloc(out.size() + 1));
  if (p) memcpy(p, out.c_str(), out.size() + 1);
  return p;
}

VB_API void vb_free(char* p) { CoTaskMemFree(p); }

// Runs a test mode on the calling thread (no UI); results go to the log. See vb_run_test.
VB_API int vb_run_test(const char* name) {
  std::string test = name ? name : "";
  if (test != "selftest" && test != "capture-test" && test != "kvm-audio-test") return 64;
  std::lock_guard<std::mutex> life(g_lifeMu);
  if (g_engine) return 65;  // not while the engine runs (same GPU and devices)
  timeBeginPeriod(1);
  CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
  GetSettings().Load();
  HINSTANCE inst = GetModuleHandleW(nullptr);
  WNDCLASSEXW wc = {sizeof(wc)};
  wc.lpfnWndProc = DefWindowProcW;
  wc.hInstance = inst;
  wc.lpszClassName = L"VidBoxTest";
  RegisterClassExW(&wc);
  HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"VidBox test", WS_POPUP, 0, 0, 640, 360, nullptr, nullptr, inst,
                              nullptr);
  int rc = 3;
  {
    auto app = std::make_unique<App>();
    app->hwnd = hwnd;
    std::string err;
    if (!hwnd || !app->renderer.Init(hwnd, &err)) {
      LogF("%s: renderer failed: %s", test.c_str(), err.c_str());
    } else {
      InitGpuWork(*app);
      if (app->pipeline.Init(app->renderer.CudaDevice(), &err)) app->pipelineReady = true;
      else LogF("%s: video decoder failed to start: %s", test.c_str(), err.c_str());
      rc = test == "selftest" ? RunSelfTest(*app) : test == "capture-test" ? RunCaptureTest(*app) : RunKvmAudioTest(*app);
      app->Shutdown();
      app->renderer.Shutdown();
    }
  }
  if (hwnd) DestroyWindow(hwnd);
  CoUninitialize();
  timeEndPeriod(1);
  return rc;
}
