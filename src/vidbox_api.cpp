// The VidBoxCore library: runs App (core.cpp) on an engine thread, in the platform's video view (host.h), and exposes
// it through the C API in vidbox_api.h.
#define VIDBOX_CORE_EXPORTS
#include "vidbox_api.h"

#include "app.h"
#include "common.h"

#ifdef _WIN32
#include <windows.h>
#include <timeapi.h>
#endif

#include <algorithm>
#include <cstdlib>
#include <cstring>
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
  std::atomic<bool> stop{false};
  std::atomic<VideoHost*> host{nullptr};  // set while the engine runs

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

// The device DLSS Neural Rendering runs on: the renderer's, on the CUDA path only (NR uses CUDA interop).
void* NrDevice(App& app) {
  return gpu::ActiveBackend() == gpu::Backend::Cuda ? app.renderer.NativeDevice() : nullptr;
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
  st.erase("password");  // protected blob: never leaves the engine
  j["settings"] = st;
  j["passwordSaved"] = s.rememberPassword && !s.passwordProtected.empty();
  j["certPinned"] = !s.certPin.empty();
  j["certPinShort"] = s.certPin.substr(0, 16);
  j["loginError"] = app.loginError;
  j["certMismatch"] = app.loginCertMismatch;
  j["fatalError"] = app.fatalError;
  j["toast"] = app.toast;

  j["gpu"] = app.renderer.AdapterName();
  j["tearingSupported"] = app.renderer.TearingSupported();
  bool vfx = VfxInitLibrary(nullptr);
  j["vfxAvailable"] = vfx;
  j["vfxSdkDir"] = vfx ? VfxSdkDir() : std::string();
  j["vfxStatus"] = VfxSdkDir();  // AMD: the runtime's version, or why it isn't available
  j["vfxBackend"] = VfxBackendName();
  j["fgFixedSteps"] = VfxFrameGenFixedSteps();
  j["srAvailable"] = vfx && VfxHasSuperRes();
  j["gpuBackend"] = gpu::BackendName();
  json modes = json::array();
  for (int i = 0; i < kVsrModeCount; ++i) modes.push_back(kVsrModes[i].name);
  j["vsrModes"] = modes;
  j["nrCompiledIn"] = NrCompiledIn();
  j["nrAvailable"] = NrCompiledIn() && NrDevice(app) != nullptr;
  j["nrRuntimePresent"] = NrRuntimePresent();
  j["nrRuntimeDir"] = NrRuntimeDir();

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
                {"nrMs", p.nrMs},
                {"nrState", p.nrState},
                {"uniqueInterval", p.uniqueInterval},
                {"kvmInterval", p.kvmInterval},
                {"lastDiff", p.lastDiff}};

  const PresentStats& ps = app.pstats;
  j["present"] = {{"outputFps", ps.outputFps},     {"fgMs", ps.fgMs},
                  {"addedLatencyMs", ps.addedLatencyMs}, {"refreshHz", ps.refreshHz},
                  {"multiplier", ps.multiplier},   {"starvations", ps.starvations},
                  {"extraBufferMs", ps.extraBufferMs}, {"fgState", ps.fgState}};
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
  if (changed("gpuPath")) app.Toast("Restart VidBox to switch the GPU path", 4.0);
  if (changed("mouseEnabled") && !s.mouseEnabled) app.ReleaseAllInput();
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
    SleepMs(30);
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

void FinishStart(Engine* e, int result) {
  std::lock_guard<std::mutex> l(e->startMu);
  e->started = true;
  e->startResult = result;
  e->startCv.notify_all();
}

// Opens the GPU in the host's view: renderer, render stream, pipeline, frame generation runtime.
bool OpenGpu(App& app, std::string* err) {
  if (!app.renderer.Init(app.view, err)) return false;
  NrSetDevice(NrDevice(app));
  gpu::SetDevice(app.renderer.GpuDevice());
  app.renderStream = gpu::CreateStream();
  std::string perr;
  if (app.pipeline.Init(app.renderer.GpuDevice(), &perr)) app.pipelineReady = true;
  else app.fatalError = "Video decoder failed to start: " + perr;
  if (!VfxInitLibrary(nullptr)) LogF("frame generation / super resolution unavailable on this system");
  return true;
}

void CloseGpu(App& app) {
  app.Shutdown();
  if (app.renderStream) gpu::DestroyStream(app.renderStream);
  app.renderStream = nullptr;
  NrShutdownLibrary();  // after the pipeline released its NR feature, before the device goes
  app.renderer.Shutdown();
}

void EngineThread(Engine* e) {
  Settings& s = GetSettings();
  auto host = CreateVideoHost();
  auto app = std::make_unique<App>();
  app->view = host.get();
  app->onToggleFullscreen = [e]() { PushEvent(e, {{"type", "toggleFullscreen"}}); };
  std::string err;
  bool hostOk = host->Create(&err);
  if (!hostOk || !OpenGpu(*app, &err)) {
    app->fatalError = hostOk ? err : "Could not create the video view: " + err;
    LogF("api: start failed: %s", app->fatalError.c_str());
    PublishState(e, *app);
    FinishStart(e, 1);
    app->renderer.Shutdown();
    host->Destroy();
    return;
  }
  host->SetInputHandler([a = app.get()](const InputEvent& ev) { return a->OnInput(ev); });
  e->host = host.get();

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
  LogF("api: engine started on %s (%s)", PlatformName(), gpu::BackendName());

  double lastState = 0;
  int lastW = -1, lastH = -1;
  while (!e->stop) {
    host->Pump();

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

    int w = 0, h = 0;
    bool visible = host->ClientSize(&w, &h) && w > 0 && h > 0;
    if (visible && (w != lastW || h != lastH)) {
      app->renderer.Resize(w, h);
      lastW = w;
      lastH = h;
    }

    // Windows waits for the swap chain here; elsewhere Present blocks for vsync, so only input is handled.
    void* frameWait = app->renderer.FrameWaitHandle();
    if (visible) host->Wait(frameWait, frameWait ? 100 : 0);
    else host->Wait(nullptr, 10);
    if (e->stop) break;

    app->Tick();

    if (visible) {
      app->LayoutVideo(float(w), float(h));
      app->renderer.BeginFrame(0.0f, 0.0f, 0.0f);
      if (app->screen == Screen::Main)
        app->renderer.DrawVideo(app->videoX0, app->videoY0, app->videoX1, app->videoY1);
      if (app->renderer.Present(s.fgEnabled || s.vsync) != Renderer::PresentResult::Ok)
        host->Wait(nullptr, 10);  // minimized or covered: don't spin
    }

    double now = NowSec();
    if (now - lastState >= 0.05) {
      lastState = now;
      PublishState(e, *app);
    }
  }

  LogF("api: engine stopping");
  e->host = nullptr;
  CloseGpu(*app);
  s.Save();
  host->SetInputHandler(nullptr);
  host->Destroy();
  app.reset();
}

}  // namespace

// ------------------------------------------------------------------ exports

VB_API int vb_api_version(void) { return VB_API_VERSION; }

VB_API int vb_start(void) {
  std::unique_lock<std::mutex> life(g_lifeMu);
  if (g_engine) return g_engine->startResult;
#ifdef _WIN32
  timeBeginPeriod(1);
#endif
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
  if (VideoHost* h = e->host.load()) h->Wake();
  if (e->thread.joinable()) e->thread.join();
  g_engine = nullptr;
  delete e;
#ifdef _WIN32
  timeEndPeriod(1);
#endif
}

VB_API vb_native_handle vb_attach(vb_native_handle parent) {
  Engine* e = g_engine;
  VideoHost* h = e ? e->host.load() : nullptr;
  if (!h || !parent) return nullptr;
  return h->Attach(parent);
}

VB_API void vb_detach(void) {
  Engine* e = g_engine;
  VideoHost* h = e ? e->host.load() : nullptr;
  if (h) h->Detach();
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
  if (VideoHost* h = e->host.load()) h->Wake();  // wake the engine if it's idle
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
  char* p = static_cast<char*>(malloc(out.size() + 1));
  if (p) memcpy(p, out.c_str(), out.size() + 1);
  return p;
}

VB_API void vb_free(char* p) { free(p); }

// Runs a test mode on the calling thread (no UI); results go to the log. See vb_run_test.
VB_API int vb_run_test(const char* name) {
  std::string test = name ? name : "";
  if (test != "selftest" && test != "capture-test" && test != "kvm-audio-test") return 64;
  std::lock_guard<std::mutex> life(g_lifeMu);
  if (g_engine) return 65;  // not while the engine runs (same GPU and devices)
#ifdef _WIN32
  timeBeginPeriod(1);
#endif
  GetSettings().Load();
  int rc = 3;
  {
    auto host = CreateVideoHost();
    auto app = std::make_unique<App>();
    app->view = host.get();
    std::string err;
    if (!host->Create(&err)) {
      LogF("%s: could not create the video view: %s", test.c_str(), err.c_str());
    } else if (!OpenGpu(*app, &err)) {
      LogF("%s: renderer failed: %s", test.c_str(), err.c_str());
      host->Destroy();
    } else {
      if (!app->pipelineReady) LogF("%s: %s", test.c_str(), app->fatalError.c_str());
      rc = test == "selftest" ? RunSelfTest(*app) : test == "capture-test" ? RunCaptureTest(*app) : RunKvmAudioTest(*app);
      CloseGpu(*app);
      host->Destroy();
    }
  }
#ifdef _WIN32
  timeEndPeriod(1);
#endif
  return rc;
}
