// Host-independent VidBox logic: source control, frame generation pacing, input forwarding and the test modes.
// Run by VidBoxCore.dll (vidbox_api.cpp).
#include "amdfg.h"
#include "app.h"
#include "common.h"
#include "d3dproc.h"
#include "input.h"

#include <windowsx.h>
#include <d3d11.h>
#include <cuda_runtime.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <thread>
#include <vector>

// ------------------------------------------------------------------ App actions

void App::Toast(const std::string& msg, double seconds) {
  toast = msg;
  toastUntil = NowSec() + seconds;
}

void App::StartLogin(bool useSavedPassword) {
  Settings& s = GetSettings();
  std::string h = host, u = user, p = pass;
  if (useSavedPassword) p = UnprotectString(s.passwordProtected);
  if (h.empty()) { loginError = "Enter the KVM address"; return; }
  loginError.clear();
  loginCertMismatch = false;
  screen = Screen::Connecting;
  kvm.SetPinnedCert(s.certPin);
  loginTask = std::async(std::launch::async, [this, h, u, p]() {
    LoginResult r;
    r.ok = kvm.Login(h, u, p, &r.error, &r.certMismatch);
    return r;
  });
  // Only remembered once the login succeeds (OnLoggedIn).
  pendingPassword = useSavedPassword ? s.passwordProtected : (remember ? ProtectString(p) : std::string());
  s.host = h;
  s.user = u;
  SecureZeroMemory(pass, sizeof(pass));
}

void App::OnLoggedIn() {
  Settings& s = GetSettings();
  s.rememberPassword = remember;
  s.passwordProtected = remember ? pendingPassword : std::string();
  pendingPassword.clear();
  if (s.certPin.empty()) {
    s.certPin = kvm.SeenCert();
    LogF("Pinned KVM certificate %s", s.certPin.c_str());
  }
  s.Save();
  pipeline.Reset();
  kvm.Start(
      [this](const uint8_t* d, size_t n, bool key, double arrival) {
        if (pipelineReady) pipeline.OnPacket(d, n, key, arrival);
      },
      [this]() { pipeline.Reset(); });
  kvm.ApplyStreamQuality(s.quality, s.zeroDelay, s.vencSmart);
  StartAudio();
  screen = Screen::Main;
}

void App::RefreshCaptureDevices() {
  captureDevices = CaptureClient::ListDevices();
  devicesScanned = true;
  Settings& s = GetSettings();
  bool found = false;
  for (auto& d : captureDevices) if (d.link == s.captureLink) { found = true; s.captureName = d.name; }
  if (!found && !captureDevices.empty() && !capture.Running()) {
    // Prefer something that looks like a capture card over a webcam.
    int pick = 0;
    for (int i = 0; i < int(captureDevices.size()); ++i) {
      std::string n = captureDevices[i].name;
      for (auto& c : n) c = char(tolower(c));
      if (n.find("capture") != std::string::npos || n.find("hdmi") != std::string::npos ||
          n.find("elgato") != std::string::npos || n.find("avermedia") != std::string::npos ||
          n.find("live gamer") != std::string::npos || n.find("usb video") != std::string::npos) { pick = i; break; }
    }
    s.captureLink = captureDevices[pick].link;
    s.captureName = captureDevices[pick].name;
  }
  LoadCaptureFormats();
}

void App::LoadCaptureFormats() {
  std::string link = GetSettings().captureLink;
  if (link.empty() || capture.Running()) return;
  if (formatTask.valid()) {
    if (formatTaskFor == link) return;
    formatTask.wait();  // a different device was picked; the old enumeration finishes quickly
    formatTask.get();
  }
  captureFormats.clear();
  captureFormatsError.clear();
  captureFormatsFor.clear();
  formatTaskFor = link;
  formatTask = std::async(std::launch::async, [link]() {
    std::string err;
    auto f = CaptureClient::ListFormats(link, &err);
    return std::make_pair(std::move(f), err);
  });
}

void App::StartCapture() {
  Settings& s = GetSettings();
  if (s.captureLink.empty()) { loginError = "Pick a capture card"; return; }
  loginError.clear();
  if (formatTask.valid()) formatTask.wait();  // the device can't be opened twice at once
  CaptureFormat want;
  want.subtype = s.captureSubtype;
  want.width = s.captureW;
  want.height = s.captureH;
  want.fpsNum = s.captureFpsNum;
  want.fpsDen = s.captureFpsDen;
  s.Save();
  pipeline.SetCaptureColorRange(s.captureRange);
  pipeline.Reset();
  renderer.ClearVideo();
  shownA = shownB = 0;
  capture.Start({s.captureName, s.captureLink}, want,
                [this](const RawFrame& f, double arrival) {
                  if (pipelineReady) pipeline.OnRawFrame(f, arrival);
                },
                [this]() { pipeline.Reset(); });
  if (!audio.Running() || audioNote.size()) StartAudio();  // format changes keep the audio running
  screen = Screen::Main;
}

void App::StartAudio() {
  Settings& s = GetSettings();
  if (!CaptureMode()) {
    // GLKVM: WebRTC audio session alongside the Direct H.264 video.
    kvm.StopAudio();
    kvmPlayer.Stop();
    if (!s.audioEnabled || !kvm.Running()) return;
    kvmPlayer.Start(48000, 2);
    kvm.StartAudio([this](const float* pcm, int frames, int rate, int ch) { kvmPlayer.Push(pcm, frames, rate, ch); });
    return;
  }
  audio.Stop();
  audioNote.clear();
  audioInputs = AudioPassthrough::ListInputs();
  int pick = -1;
  if (!s.captureAudioId.empty())
    for (int i = 0; i < int(audioInputs.size()); ++i) if (audioInputs[i].id == s.captureAudioId) pick = i;
  if (pick < 0) pick = AudioPassthrough::MatchInput(audioInputs, s.captureName);
  audioInputName = pick >= 0 ? audioInputs[pick].name : std::string();
  if (!s.audioEnabled) return;
  if (pick < 0) {
    audioNote = s.captureAudioId.empty() ? "No audio input found for this capture card. Pick one below."
                                         : "The selected audio input isn't connected.";
    LogF("audio: %s", audioNote.c_str());
    return;
  }
  audio.Start(audioInputs[pick]);
}

void App::Logout() {
  ReleaseMouseCapture();
  if (capture.Running()) {
    audio.Stop();
    capture.Stop();
    devicesScanned = false;  // rescan when the start screen shows
  } else {
    kvm.Logout();
    kvmPlayer.Stop();
  }
  pipeline.Reset();
  renderer.ClearVideo();
  shownA = shownB = 0;
  screen = Screen::Login;
}

static void ReleaseButtons(App* app) {
  static const char* names[] = {"left", "right", "middle", "up", "down"};
  for (int i = 0; i < 5; ++i)
    if (app->buttonsDown & (1u << i)) app->kvm.SendMouseButton(names[i], false);
  app->buttonsDown = 0;
  ReleaseCapture();
}

void App::ReleaseMouseCapture() {
  if (!relativeCaptured) return;
  RAWINPUTDEVICE rid = {0x01, 0x02, RIDEV_REMOVE, nullptr};
  RegisterRawInputDevices(&rid, 1, sizeof(rid));
  ClipCursor(nullptr);
  relativeCaptured = false;
  cursorHidden = false;
  ReleaseButtons(this);
}

static void CaptureRelativeMouse(App* app) {
  RAWINPUTDEVICE rid = {0x01, 0x02, 0, app->hwnd};
  if (!RegisterRawInputDevices(&rid, 1, sizeof(rid))) return;
  RECT rc;
  GetClientRect(app->hwnd, &rc);
  MapWindowPoints(app->hwnd, nullptr, reinterpret_cast<POINT*>(&rc), 2);
  ClipCursor(&rc);
  app->relativeCaptured = true;
  app->cursorHidden = true;
  SetCursor(nullptr);
  app->Toast("Mouse captured. Press Ctrl+Alt to release.", 4.0);
}

void App::ReleaseAllInput() {
  kvm.ReleaseAllKeys();
  ReleaseButtons(this);
  ReleaseMouseCapture();
}

void App::SendKeyCombo(std::initializer_list<const char*> keys) {
  for (const char* k : keys) kvm.SendKey(k, true);
  Sleep(30);
  std::vector<const char*> rev(keys);
  std::reverse(rev.begin(), rev.end());
  for (const char* k : rev) kvm.SendKey(k, false);
}

// ------------------------------------------------------------------ Frame generation presentation

// CUDA: wait for the copies on the render stream. D3D11: nothing to wait for (one immediate context runs everything in
// order, so the pipeline can't overwrite a slot before the copies queued from it).
static void SyncRender(App& app) {
  if (UsingCuda()) cudaStreamSynchronize(app.renderStream);
}

// Starts (asynchronously) the frame generator for the active backend: NVIDIA VFG on CUDA, AMD FRC on D3D11.
static void EnsureFrameGen(App& app, int w, int h) {
  Settings& s = GetSettings();
  const char* vendor = UsingCuda() ? "NVIDIA" : "AMD";
  if (app.fgPending.valid() && app.fgPending.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
    auto fg = app.fgPending.get();
    if (fg && fg->Ready()) {
      app.fg = std::move(fg);
      app.pstats.fgState = "Active";
    } else {
      memcpy(app.fgFailKey, app.fgPendingKey, sizeof(app.fgFailKey));
      app.pstats.fgState = std::string("Could not start ") + vendor +
                           " frame generation (see %APPDATA%\\VidBox\\vidbox.log)";
    }
  }
  int q = std::clamp(s.fgQuality, 0, 2);
  int key[3] = {w, h, q};
  if (app.fg && !app.fg->Ready()) {
    // AMD FRC stopped returning frames: show real frames, and don't retry with the same settings.
    app.fg.reset();
    memcpy(app.fgFailKey, key, sizeof(key));
    app.pstats.fgState = "Could not run AMD frame generation (see %APPDATA%\\VidBox\\vidbox.log)";
  }
  app.pstats.fgName = app.fg ? app.fg->Name() : "";
  if (app.fg && app.fg->Width() == w && app.fg->Height() == h && app.fg->Quality() == q) {
    app.pstats.fgState = "Active";
    return;
  }
  if (memcmp(key, app.fgFailKey, sizeof(key)) == 0) return;
  if (app.fgPending.valid()) return;
  app.fg.reset();
  app.pstats.fgName.clear();
  memcpy(app.fgPendingKey, key, sizeof(key));

  if (UsingD3D11()) {
    if (!AmfInitLibrary()) {
      memcpy(app.fgFailKey, key, sizeof(key));
      app.pstats.fgState = "Could not start frame generation: " + AmfStatus() + ".";
      return;
    }
    app.pstats.fgState = "Preparing AMD frame generation...";
    app.fgPending = std::async(std::launch::async, [=]() -> std::unique_ptr<FrameGenerator> {
      auto fg = std::make_unique<AmdFrameGen>();
      std::string err;
      if (!fg->Init(w, h, q, &err)) {
        LogF("frame generation init failed: %s", err.c_str());
        return nullptr;
      }
      return fg;
    });
    return;
  }

  app.pstats.fgState = "Preparing frame generation (the first run can take a minute)...";
  int dev = app.renderer.CudaDevice();
  cudaStream_t stream = app.renderStream;
  app.fgPending = std::async(std::launch::async, [=]() -> std::unique_ptr<FrameGenerator> {
    cudaSetDevice(dev);
    auto fg = std::make_unique<FrameGen>();
    std::string err;
    if (!fg->Init(w, h, q, stream, &err)) {
      LogF("frame generation init failed: %s", err.c_str());
      return nullptr;
    }
    return fg;
  });
}

static void UpdateVideo(App& app) {
  if (app.screen != Screen::Main || !app.pipelineReady) return;
  Settings& s = GetSettings();
  PresentStats& ps = app.pstats;
  double now = NowSec();
  ps.refreshHz = app.renderer.RefreshRate();
  ps.outputFps = app.outRate.Rate(now);
  ps.fgMs = app.fgMs.value;

  // On the D3D11 path, frame generation needs AMD's runtime. Without it (Intel, or NVIDIA forced onto D3D11), an
  // enabled setting carried over from another PC would only add the pacing delay, so present as if it were off.
  bool fgPossible = !UsingD3D11() || AmfInitLibrary();
  if (s.fgEnabled && !fgPossible) {
    ps.fgState = "Could not start frame generation: " + AmfStatus() + ".";
    ps.fgName.clear();
  }

  if (!s.fgEnabled || !fgPossible) {
    // Lowest latency: always show the newest decoded frame.
    ps.addedLatencyMs = 0;
    ps.multiplier = 1;
    app.vclock = 0;
    Pipeline::Frame f;
    if (app.pipeline.PickLatest(&f)) {
      if (f.id != app.shownA || app.shownStep != -1) {
        if (app.renderer.UploadVideo(app.pipeline.SlotImage(f.slot), app.renderStream)) {
          SyncRender(app);
          app.shownA = f.id;
          app.shownB = 0;
          app.shownStep = -1;
          app.outRate.Tick(now);
        }
      }
      app.pipeline.Release(f);
    }
    return;
  }

  // A steady clock advancing one refresh per loop iteration (the loop is vsync-locked).
  double period = 1.0 / ps.refreshHz;
  if (app.vclock == 0 || std::fabs(now - app.vclock) > 2 * period) app.vclock = now;
  else {
    app.vclock += period;
    app.vclock += 0.1 * (now - app.vclock);
  }

  double interval = std::clamp(app.pipeline.UniqueInterval(), 1.0 / 240, 0.1);
  int M = 0;  // 0 = new frame every refresh
  switch (s.fgTarget) {
    case FgTarget::MatchDisplay: M = 0; break;
    case FgTarget::X2: M = 2; break;
    case FgTarget::X3: M = 3; break;
    case FgTarget::X4: M = 4; break;
    case FgTarget::Custom: M = std::clamp(int(std::lround(s.fgCustomFps * interval)), 1, 8); break;
  }
  // AMD FRC only makes the midpoint: one generated frame per real one, whatever the target.
  if (UsingD3D11()) M = 2;
  ps.multiplier = M ? M : std::max(1, int(std::lround(interval * ps.refreshHz)));

  if (s.fgAdaptiveBuffer) {
    if (app.extraBufferMs > 0 && now - app.lastStarveTime > 5.0) {
      app.extraBufferMs = std::max(0.0, app.extraBufferMs - 1.0);
      app.lastStarveTime = now;
    }
  } else {
    app.extraBufferMs = 0;
  }
  ps.extraBufferMs = app.extraBufferMs;
  // Show content from one game frame (+ jitter buffer) in the past, so the next real frame is always
  // available to interpolate towards.
  double delay = interval + (s.fgBufferMs + app.extraBufferMs) / 1000.0;
  ps.addedLatencyMs = delay * 1000.0;
  Pipeline::Pick p = app.pipeline.PickAt(app.vclock - delay, s.fgMaxGapMs / 1000.0);
  if (!p.hasA) {
    app.pipeline.Release(p);
    if (ps.fgState.empty()) ps.fgState = "Waiting for video";
    return;
  }
  if (p.starved && p.a.id != app.lastStarveId) {
    app.lastStarveId = p.a.id;
    ps.starvations++;
    if (s.fgAdaptiveBuffer) app.extraBufferMs = std::min(30.0, app.extraBufferMs + 2.0);
    app.lastStarveTime = now;
  }
  EnsureFrameGen(app, p.a.width, p.a.height);
  bool fgReady = app.fg && app.fg->Ready() && app.fg->Width() == p.a.width && app.fg->Height() == p.a.height;

  // Decide what to show: a real frame, or a generated one at timestep tq.
  uint64_t keyA, keyB = 0;
  int keyStep = -1;
  const GpuImage* real = nullptr;
  bool generate = false;
  float tq = 0;
  auto showReal = [&](const Pipeline::Frame& f) {
    keyA = f.id;
    real = &app.pipeline.SlotImage(f.slot);
  };
  if (!p.hasB || !p.interpolate) {
    showReal(p.a);
  } else {
    int step;
    if (M > 0) { step = int(std::floor(p.t * M + 1e-4)); tq = float(step) / M; }
    else { step = int(p.t * 1000); tq = p.t; }
    if (tq < 0.01f) showReal(p.a);
    else if (tq > 0.99f) showReal(p.b);
    else if (fgReady) { generate = true; keyA = p.a.id; keyB = p.b.id; keyStep = step; }
    else showReal(tq < 0.5f ? p.a : p.b);
  }

  if (keyA == app.shownA && keyB == app.shownB && keyStep == app.shownStep) {
    app.pipeline.Release(p);
    return;  // nothing new to show this refresh
  }

  bool ok = false;
  if (generate) {
    double g0 = NowSec();
    const GpuImage* out =
        app.fg->Run(app.pipeline.SlotImage(p.a.slot), p.a.id, app.pipeline.SlotImage(p.b.slot), p.b.id, tq);
    if (out) {
      ok = app.renderer.UploadVideo(*out, app.renderStream);
      SyncRender(app);
      app.fgMs.Add((NowSec() - g0) * 1000, 0.05);
    }
    if (!ok) {  // fall back to the nearest real frame
      showReal(tq < 0.5f ? p.a : p.b);
      keyB = 0;
      keyStep = -1;
    }
  }
  if (!ok && real) {
    ok = app.renderer.UploadVideo(*real, app.renderStream);
    SyncRender(app);
  }
  if (ok) {
    app.shownA = keyA;
    app.shownB = keyB;
    app.shownStep = keyStep;
    app.outRate.Tick(now);
  }
  app.pipeline.Release(p);
}

static void PollTasks(App& app) {
  if (app.loginTask.valid() && app.loginTask.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
    LoginResult r = app.loginTask.get();
    if (r.ok) {
      app.OnLoggedIn();
    } else {
      app.screen = Screen::Login;
      app.loginError = r.error;
      app.loginCertMismatch = r.certMismatch;
    }
  }
  if (app.formatTask.valid() && app.formatTask.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
    auto r = app.formatTask.get();
    app.captureFormats = std::move(r.first);
    app.captureFormatsError = r.second;
    app.captureFormatsFor = app.formatTaskFor;
  }
  if (app.toastUntil && NowSec() > app.toastUntil) { app.toast.clear(); app.toastUntil = 0; }
}

static void SendPendingMouse(App& app) {
  double now = NowSec();
  if (app.absPending && now - app.lastAbsSend >= 0.010) {
    app.kvm.SendMouseMove(app.absX, app.absY);
    app.absPending = false;
    app.lastAbsSend = now;
  }
  app.kvm.FlushRelative();
}

// ------------------------------------------------------------------ Input

static bool InVideo(App* a, int x, int y) {
  return a->renderer.HasVideo() && x >= a->videoX0 && x < a->videoX1 && y >= a->videoY0 && y < a->videoY1;
}

static void MapAbsolute(App* a, int x, int y) {
  double nx = std::clamp((x - a->videoX0) / std::max(1.0f, a->videoX1 - a->videoX0), 0.0f, 1.0f);
  double ny = std::clamp((y - a->videoY0) / std::max(1.0f, a->videoY1 - a->videoY0), 0.0f, 1.0f);
  a->absX = int(std::lround(nx * 65535.0 - 32768.0));
  a->absY = int(std::lround(ny * 65535.0 - 32768.0));
  a->absPending = true;
}

static bool MouseActive(App* a) {
  // A capture card has no way back to the console, so input is only forwarded in KVM mode.
  return a->screen == Screen::Main && !a->CaptureMode() && GetSettings().mouseEnabled;
}

static void OnMouseButton(App* a, int index, bool down, LPARAM lp) {
  static const char* names[] = {"left", "right", "middle", "up", "down"};
  if (!MouseActive(a)) return;
  unsigned bit = 1u << index;
  int x = GET_X_LPARAM(lp), y = GET_Y_LPARAM(lp);
  if (down) {
    if (!a->relativeCaptured && !InVideo(a, x, y)) return;
    if (!a->status.mouseAbsolute && !a->relativeCaptured) {
      CaptureRelativeMouse(a);  // first click only captures the mouse
      return;
    }
    if (a->status.mouseAbsolute) {
      MapAbsolute(a, x, y);
      a->kvm.SendMouseMove(a->absX, a->absY);
      a->absPending = false;
    }
    a->kvm.SendMouseButton(names[index], true);
    a->buttonsDown |= bit;
    SetCapture(a->hwnd);
  } else if (a->buttonsDown & bit) {
    a->kvm.SendMouseButton(names[index], false);
    a->buttonsDown &= ~bit;
    if (!a->buttonsDown && !a->relativeCaptured) ReleaseCapture();
  }
}

static bool OnKey(App* a, UINT msg, WPARAM wp, LPARAM lp) {
  if (a->screen != Screen::Main) return false;
  bool down = msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN;
  if (wp == VK_F11) {
    if (down && !(lp & (1 << 30)) && a->onToggleFullscreen) a->onToggleFullscreen();
    return true;
  }
  if (a->relativeCaptured && down && (GetKeyState(VK_CONTROL) & 0x8000) && (GetKeyState(VK_MENU) & 0x8000)) {
    a->kvm.ReleaseAllKeys();
    a->ReleaseMouseCapture();
    a->Toast("Mouse released");
    return true;
  }
  if (a->CaptureMode() || !GetSettings().keyboardEnabled) return false;
  const char* code = KeyCodeFromMessage(wp, lp);
  if (!code) return false;
  a->kvm.SendKey(code, down);
  return true;
}

static void OnWheel(App* a, int delta, bool horizontal, int sx, int sy) {
  if (!MouseActive(a)) return;
  POINT pt = {sx, sy};
  ScreenToClient(a->hwnd, &pt);
  if (!a->relativeCaptured && !InVideo(a, pt.x, pt.y)) return;
  const Settings& s = GetSettings();
  a->wheelAccum += delta;
  while (std::abs(a->wheelAccum) >= WHEEL_DELTA) {
    int sign = a->wheelAccum > 0 ? 1 : -1;
    int v = sign * s.scrollRate * (s.reverseScroll ? -1 : 1);
    if (horizontal) a->kvm.SendWheel(-v, 0);
    else a->kvm.SendWheel(0, v);
    a->wheelAccum -= sign * WHEEL_DELTA;
  }
}

// ------------------------------------------------------------------ Window messages

bool App::HandleCursor(HWND hwnd, UINT msg, WPARAM, LPARAM lp) {
  if (msg != WM_SETCURSOR || LOWORD(lp) != HTCLIENT) return false;
  POINT pt;
  GetCursorPos(&pt);
  ScreenToClient(hwnd, &pt);
  bool hide = cursorHidden || (screen == Screen::Main && !CaptureMode() && !GetSettings().showCursor &&
                               status.mouseAbsolute && InVideo(this, pt.x, pt.y));
  if (!hide) return false;
  SetCursor(nullptr);
  return true;
}

bool App::HandleInput(HWND, UINT msg, WPARAM wp, LPARAM lp, LRESULT* result) {
  App* a = this;
  *result = 0;
  switch (msg) {
    case WM_KEYDOWN: case WM_SYSKEYDOWN: case WM_KEYUP: case WM_SYSKEYUP:
      return OnKey(a, msg, wp, lp);
    case WM_SYSCOMMAND:
      return (wp & 0xFFF0) == SC_KEYMENU;  // Alt is forwarded to the console, don't open the menu
    case WM_MOUSEMOVE:
      if (MouseActive(a) && a->status.mouseAbsolute && !a->relativeCaptured) {
        int x = GET_X_LPARAM(lp), y = GET_Y_LPARAM(lp);
        if (a->buttonsDown || InVideo(a, x, y)) MapAbsolute(a, x, y);
      }
      return false;
    case WM_LBUTTONDOWN: case WM_LBUTTONDBLCLK: OnMouseButton(a, 0, true, lp); return false;
    case WM_LBUTTONUP: OnMouseButton(a, 0, false, lp); return false;
    case WM_RBUTTONDOWN: case WM_RBUTTONDBLCLK: OnMouseButton(a, 1, true, lp); return false;
    case WM_RBUTTONUP: OnMouseButton(a, 1, false, lp); return false;
    case WM_MBUTTONDOWN: case WM_MBUTTONDBLCLK: OnMouseButton(a, 2, true, lp); return false;
    case WM_MBUTTONUP: OnMouseButton(a, 2, false, lp); return false;
    case WM_XBUTTONDOWN: case WM_XBUTTONDBLCLK:
      OnMouseButton(a, GET_XBUTTON_WPARAM(wp) == XBUTTON1 ? 3 : 4, true, lp);
      *result = TRUE;
      return true;
    case WM_XBUTTONUP:
      OnMouseButton(a, GET_XBUTTON_WPARAM(wp) == XBUTTON1 ? 3 : 4, false, lp);
      *result = TRUE;
      return true;
    case WM_MOUSEWHEEL:
      OnWheel(a, GET_WHEEL_DELTA_WPARAM(wp), false, GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
      return false;
    case WM_MOUSEHWHEEL:
      OnWheel(a, GET_WHEEL_DELTA_WPARAM(wp), true, GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
      return false;
    case WM_INPUT:
      if (a->relativeCaptured) {
        RAWINPUT ri;
        UINT sz = sizeof(ri);
        if (GetRawInputData(reinterpret_cast<HRAWINPUT>(lp), RID_INPUT, &ri, &sz, sizeof(RAWINPUTHEADER)) != UINT(-1) &&
            ri.header.dwType == RIM_TYPEMOUSE && !(ri.data.mouse.usFlags & MOUSE_MOVE_ABSOLUTE)) {
          double k = GetSettings().relativeSense / 10.0;
          int dx = int(std::lround(ri.data.mouse.lLastX * k)), dy = int(std::lround(ri.data.mouse.lLastY * k));
          if (dx || dy) a->kvm.SendMouseRelative(dx, dy);
        }
      }
      return false;
    case WM_ACTIVATEAPP:
      if (!wp) a->ReleaseAllInput();
      return false;
    case WM_KILLFOCUS:
      a->kvm.ReleaseAllKeys();
      return false;
  }
  return false;
}

// ------------------------------------------------------------------ Per-frame work

void App::Tick() {
  const Settings& s = GetSettings();
  PollTasks(*this);
  status = kvm.Status();
  cstatus = capture.Status();
  double sync = (s.audioSync && s.fgEnabled) ? pstats.addedLatencyMs : 0.0;
  if (CaptureMode()) {
    astatus = audio.Status();
    audio.SetVolume(s.audioVolume);
    audio.SetMuted(s.audioMuted);
    audio.SetExtraDelayMs(sync + s.audioOffsetMs);
  } else {
    astatus = kvmPlayer.Status();
    kvmPlayer.SetVolume(s.audioVolume);
    kvmPlayer.SetMuted(s.audioMuted);
    kvmPlayer.SetExtraDelayMs(sync + s.audioOffsetMs);
  }
  stats = pipeline.Stats();
  UpdateVideo(*this);
  SendPendingMouse(*this);
}

void App::LayoutVideo(float aw, float ah) {
  videoX0 = videoY0 = videoX1 = videoY1 = 0;
  if (!renderer.HasVideo() || aw <= 0 || ah <= 0) return;
  float vw = float(renderer.VideoWidth()), vh = float(renderer.VideoHeight());
  // Super resolution changes the texture size but not the picture's shape; layout uses the texture aspect.
  float x0, y0, x1, y1;
  switch (GetSettings().layout) {
    case VideoLayout::Stretch: x0 = 0; y0 = 0; x1 = aw; y1 = ah; break;
    case VideoLayout::Original: {
      float sw = float(stats.decodedW ? stats.decodedW : vw), sh = float(stats.decodedH ? stats.decodedH : vh);
      float k = std::min(1.0f, std::min(aw / sw, ah / sh));
      float w = sw * k, h = sh * k;
      x0 = std::floor((aw - w) * 0.5f); y0 = std::floor((ah - h) * 0.5f); x1 = x0 + w; y1 = y0 + h;
      break;
    }
    default: {
      float k = std::min(aw / vw, ah / vh);
      float w = vw * k, h = vh * k;
      x0 = std::floor((aw - w) * 0.5f); y0 = std::floor((ah - h) * 0.5f); x1 = x0 + w; y1 = y0 + h;
      break;
    }
  }
  videoX0 = x0; videoY0 = y0; videoX1 = x1; videoY1 = y1;
}

VideoMessage App::CurrentVideoMessage() const {
  VideoMessage m;
  const KvmStatus& st = status;
  if (CaptureMode()) {
    const CaptureStatus& cs = cstatus;
    if (!cs.error.empty()) {
      m.title = "Capture card problem";
      m.lines.push_back(cs.error);
      m.retry = true;
    } else if (!cs.opened) {
      m.title = "Opening the capture card...";
    } else if (!cs.signal) {
      m.title = "No signal";
      m.lines = {"Make sure the Xbox is powered on and not in rest mode.",
                 "Check the HDMI cable between the Xbox and the capture card.",
                 "If the card can't capture the console's mode, set the Xbox to 1080p 60Hz."};
    } else if (!renderer.HasVideo()) {
      m.title = "Waiting for the first frame...";
    }
  } else if (!st.eventsConnected) {
    m.title = "Connecting to the KVM...";
  } else if (!st.sourceOnline) {
    m.title = "No HDMI signal";
    m.lines = {"Make sure the Xbox is powered on and not in rest mode.",
               "Check the HDMI cable between the Xbox and the KVM.",
               "If it persists, set the Xbox to 1080p 60Hz in TV & display options."};
  } else if (!st.mediaConnected) {
    m.title = "Starting video stream...";
    if (!st.mediaError.empty()) m.lines.push_back(st.mediaError);
  } else if (!renderer.HasVideo()) {
    m.title = "Waiting for the first frame...";
  }
  return m;
}

void App::Shutdown() {
  ReleaseMouseCapture();
  kvm.Stop();
  kvmPlayer.Stop();
  audio.Stop();
  capture.Stop();
  if (formatTask.valid()) formatTask.wait();
  if (loginTask.valid()) loginTask.wait();
  if (fgPending.valid()) fgPending.wait();
  fg.reset();
  pipeline.Shutdown();
}

// ------------------------------------------------------------------ Self test (no KVM needed)

// Runs fn while another thread uses the immediate context every few ms, as the engine's present and decode do (a clear
// and a Flush under GpuLock). Returns the longest of the uses that overlapped fn, in ms, waiting for GpuLock included:
// how long fn held up the video.
template <typename F>
static double LongestContextUse(int w, int h, F&& fn) {
  GpuImage img;
  if (!img.Alloc(w, h)) {
    fn();
    return -1;
  }
  std::atomic<bool> stop{false}, running{false};
  std::atomic<int> uses{0};
  double longest = 0;
  std::thread user([&] {
    const float c[4] = {};
    while (!stop) {
      double t = NowSec();
      {
        GpuLock lock;
        GpuContext()->ClearUnorderedAccessViewFloat(img.uav, c);
        GpuContext()->Flush();
      }
      if (running) longest = std::max(longest, NowSec() - t);
      ++uses;
      Sleep(4);
    }
  });
  // The first uses aren't counted: after an FRC Shutdown, the next Flush takes 30-45 ms (Radeon 8060S), which isn't
  // fn's doing.
  while (uses < 2) std::this_thread::yield();
  running = true;
  fn();
  stop = true;
  user.join();
  img.Free();
  return longest * 1000;
}

// D3D11 backend: checks the compute shaders against known values, then AMD frame generation if AMF is present.
// Returns 0 if everything passed, 1 on a failure, 2 if the conversions passed but there is no AMD frame generation.
static int RunSelfTestD3D11(App& app) {
  LogF("=== self test (D3D11 backend, %s) ===", Narrow(app.renderer.AdapterName()).c_str());
  int failures = 0;
  D3DProc proc;
  std::string err;
  if (!proc.Init(&err)) {
    LogF("selftest: D3D11 compute shaders FAILED: %s", err.c_str());
    return 1;
  }
  auto expect = [&](const char* what, const GpuImage& img, int x, int y, int r, int g, int b) {
    uint8_t px[4] = {};
    bool read = proc.ReadPixel(img, x, y, px);
    bool ok = read && std::abs(px[0] - r) <= 2 && std::abs(px[1] - g) <= 2 && std::abs(px[2] - b) <= 2;
    LogF("selftest: %-34s %s (got %u,%u,%u, want %d,%d,%d)", what, ok ? "ok" : "FAILED", px[0], px[1], px[2], r, g, b);
    if (!ok) ++failures;
  };

  // NV12, limited range: left half white (Y 235), right half black (Y 16), neutral chroma.
  {
    const int W = 64, H = 32;
    std::vector<uint8_t> buf(size_t(W) * H * 3 / 2, 128);
    for (int y = 0; y < H; ++y)
      for (int x = 0; x < W; ++x) buf[size_t(y) * W + x] = x < W / 2 ? 235 : 16;
    D3DProc::HostFrame f;
    f.layout = D3DProc::Layout::NV12;
    f.width = W;
    f.height = H;
    f.data[0] = buf.data();
    f.pitch[0] = W;
    f.rows[0] = H;
    f.data[1] = buf.data() + size_t(W) * H;
    f.pitch[1] = W;
    f.rows[1] = H / 2;
    GpuImage img;
    if (!proc.ConvertHost(f, ColorParams{true, false}, img)) { LogF("selftest: NV12 convert FAILED"); ++failures; }
    else {
      expect("NV12 limited white", img, 4, 4, 255, 255, 255);
      expect("NV12 limited black", img, W - 4, 4, 0, 0, 0);
    }
    img.Free();
  }
  // YUY2, BT.709 limited range red (Y 63, Cb 102, Cr 240).
  {
    const int W = 16, H = 8;
    std::vector<uint8_t> buf(size_t(W) * 2 * H);
    for (size_t i = 0; i < buf.size(); i += 4) { buf[i] = 63; buf[i + 1] = 102; buf[i + 2] = 63; buf[i + 3] = 240; }
    D3DProc::HostFrame f;
    f.layout = D3DProc::Layout::YUY2;
    f.width = W;
    f.height = H;
    f.data[0] = buf.data();
    f.pitch[0] = W * 2;
    f.rows[0] = H;
    GpuImage img;
    if (!proc.ConvertHost(f, ColorParams{true, false}, img)) { LogF("selftest: YUY2 convert FAILED"); ++failures; }
    else expect("YUY2 BT.709 red", img, 5, 3, 255, 1, 0);
    img.Free();
  }
  // Bottom-up BGRX: the first row in memory is the bottom of the picture.
  {
    const int W = 8, H = 4;
    std::vector<uint8_t> buf(size_t(W) * 4 * H, 0);
    for (int x = 0; x < W; ++x) { buf[size_t(x) * 4 + 0] = 255; buf[size_t(x) * 4 + 3] = 255; }  // memory row 0: blue
    D3DProc::HostFrame f;
    f.layout = D3DProc::Layout::BGRXBottomUp;
    f.width = W;
    f.height = H;
    f.data[0] = buf.data();
    f.pitch[0] = W * 4;
    f.rows[0] = H;
    GpuImage img;
    if (!proc.ConvertHost(f, ColorParams{}, img)) { LogF("selftest: BGRX convert FAILED"); ++failures; }
    else {
      expect("BGRX bottom-up (bottom row blue)", img, 2, H - 1, 0, 0, 255);
      expect("BGRX bottom-up (top row black)", img, 2, 0, 0, 0, 0);
    }
    img.Free();
  }

  // Repeated-frame detection: identical images, then 40 vs 200 (a luma difference of 160 everywhere).
  const int W = 1920, H = 1080;
  GpuImage a, b;
  if (!a.Alloc(W, H) || !b.Alloc(W, H) || !proc.Fill(a, 40) || !proc.Fill(b, 200)) {
    LogF("selftest: could not allocate test images");
    return 1;
  }
  {
    unsigned long long r[2];
    int n = proc.FrameDiff(a, a, r);
    bool same = n > 0 && r[0] == 0 && r[1] == 0;
    n = proc.FrameDiff(a, b, r);
    bool diff = n > 0 && r[0] == 160ull * unsigned(n) && r[1] == unsigned(n);
    LogF("selftest: frame difference                 %s (%d samples, sum %llu, changed %llu)",
         same && diff ? "ok" : "FAILED", n, r[0], r[1]);
    if (!same || !diff) ++failures;
  }
  LogF("selftest: D3D11VA decoding                 %s",
       proc.Nv12Supported() ? "available" : "unavailable (NV12 textures can't be read by shaders)");

  // AMD frame generation.
  bool amf = AmfInitLibrary();
  LogF("selftest: %s", AmfStatus().c_str());
  for (int q = 0; amf && q <= 2; ++q) {
    AmdFrameGen fg;
    double t0 = NowSec(), initMs = 0;
    bool ok = false;
    // The engine starts FRC on another thread while it presents: Init mustn't keep the immediate context from it (the
    // first Init on a PC compiles FRC's shaders, which takes seconds).
    double heldMs = LongestContextUse(W, H, [&] {
      t0 = NowSec();
      ok = fg.Init(W, H, q, &err);
      initMs = (NowSec() - t0) * 1000;
    });
    if (!ok) {
      LogF("selftest: AMD FRC q%d init FAILED: %s", q, err.c_str());
      ++failures;
      continue;
    }
    const double kMaxHeldMs = 10;
    LogF("selftest: AMD FRC q%d init %.0f ms, longest GPU context wait meanwhile %.1f ms%s", q, initMs, heldMs,
         heldMs > kMaxHeldMs ? " FAILED" : "");
    if (heldMs > kMaxHeldMs) ++failures;
    // Consecutive frames as the presentation loop feeds them: frame k (id k + 1) is a for even k, b for odd k, and
    // each run interpolates frame k -> k + 1. The first 5 runs are a warm-up.
    const int warmup = 5, N = 60;
    const GpuImage* out = nullptr;
    int produced = 0;
    for (int k = 0; k < warmup + N; ++k) {
      if (k == warmup) t0 = NowSec();
      out = fg.Run(k & 1 ? b : a, uint64_t(k) + 1, k & 1 ? a : b, uint64_t(k) + 2, 0.5f);
      if (out && k >= warmup) ++produced;
    }
    uint8_t px[4] = {};
    if (out) proc.ReadPixel(*out, W / 2, H / 2, px);  // also waits for the GPU
    double ms = (NowSec() - t0) * 1000 / N;
    LogF("selftest: AMD FRC q%d 1080p: %.2f ms/frame (max %.0f fps), %d/%d generated, mid pixel %u,%u,%u", q, ms,
         1000 / ms, produced, N, px[0], px[1], px[2]);
    if (produced < N) ++failures;
  }
  a.Free();
  b.Free();
  LogF("=== self test done, %d failure(s)%s ===", failures, amf ? "" : ", no AMD frame generation on this GPU");
  return failures ? 1 : amf ? 0 : 2;
}

int RunSelfTest(App& app) {
  if (UsingD3D11()) return RunSelfTestD3D11(app);
  LogF("=== self test ===");
  int dev = app.renderer.CudaDevice();
  cudaSetDevice(dev);
  cudaStream_t st = app.renderStream;
  const int W = 1920, H = 1080;
  GpuImage a, b;
  a.Alloc(W, H);
  b.Alloc(W, H);
  cudaMemset2D(a.ptr, a.pitch, 40, size_t(W) * 4, H);
  cudaMemset2D(b.ptr, b.pitch, 200, size_t(W) * 4, H);
  int failures = 0;
  if (!VfxInitLibrary(nullptr)) { LogF("selftest: VFX SDK missing"); return 2; }

  for (int q = 0; q <= 2; ++q) {
    FrameGen fg;
    std::string err;
    double t0 = NowSec();
    if (!fg.Init(W, H, q, st, &err)) { LogF("selftest: FrameGen q%d init FAILED: %s", q, err.c_str()); ++failures; continue; }
    LogF("selftest: FrameGen q%d init %.0f ms", q, (NowSec() - t0) * 1000);
    for (int i = 0; i < 5; ++i) { fg.Run(a, b, 0.5f, false); cudaStreamSynchronize(st); }  // warm up
    const int N = 60;
    t0 = NowSec();
    const GpuImage* out = nullptr;
    for (int i = 0; i < N; ++i) out = fg.Run(a, b, float(i % 9 + 1) / 10.0f, false);
    cudaStreamSynchronize(st);
    double ms = (NowSec() - t0) * 1000 / N;
    unsigned char px[4] = {};
    if (out) cudaMemcpy(px, out->ptr + (H / 2) * out->pitch + (W / 2) * 4, 4, cudaMemcpyDeviceToHost);
    LogF("selftest: FrameGen q%d 1080p: %.2f ms/frame (max %.0f fps), mid pixel %u,%u,%u", q, ms, 1000 / ms, px[0], px[1], px[2]);
    if (!out) ++failures;
  }

  int modes[] = {3, 21, 23};
  for (int m : modes) {
    SuperRes sr;
    std::string err;
    if (!sr.Init(W, H, 2560, 1440, m, st, &err)) { LogF("selftest: VSR mode %d init FAILED: %s", m, err.c_str()); ++failures; continue; }
    GpuImage o;
    o.Alloc(2560, 1440);
    for (int i = 0; i < 3; ++i) sr.Run(a, o);
    cudaStreamSynchronize(st);
    double t0 = NowSec();
    for (int i = 0; i < 30; ++i) sr.Run(a, o);
    cudaStreamSynchronize(st);
    LogF("selftest: VSR mode %d 1080p->1440p: %.2f ms/frame", m, (NowSec() - t0) * 1000 / 30);
  }
  LogF("=== self test done, %d failure(s) ===", failures);
  return failures ? 1 : 0;
}

// Lists capture devices and formats, then streams the saved (or first) device through the pipeline for 5 s.
int RunCaptureTest(App& app) {
  LogF("=== capture test ===");
  auto devs = CaptureClient::ListDevices();
  LogF("capturetest: %d device(s)", int(devs.size()));
  for (auto& d : devs) {
    std::string err;
    auto fmts = CaptureClient::ListFormats(d.link, &err);
    LogF("capturetest: \"%s\" %d format(s)%s%s", d.name.c_str(), int(fmts.size()), err.empty() ? "" : " - ", err.c_str());
    for (auto& f : fmts) LogF("capturetest:    %s", f.Label().c_str());
    int def = CaptureClient::PickDefault(fmts);
    if (def >= 0) LogF("capturetest:    default -> %s", fmts[def].Label().c_str());
  }
  if (devs.empty()) return 2;
  const Settings& s = GetSettings();
  CaptureDevice dev = devs[0];
  for (auto& d : devs) if (d.link == s.captureLink) dev = d;
  std::atomic<int> frames{0};
  app.capture.Start(dev, CaptureFormat(), [&](const RawFrame& f, double arrival) {
    frames++;
    app.pipeline.OnRawFrame(f, arrival);
  }, [&]() { app.pipeline.Reset(); });
  auto ains = AudioPassthrough::ListInputs();
  for (auto& a : ains) LogF("capturetest: audio input \"%s\"", a.name.c_str());
  int ai = AudioPassthrough::MatchInput(ains, dev.name);
  LogF("capturetest: audio match -> %s", ai >= 0 ? ains[ai].name.c_str() : "(none)");
  if (ai >= 0) app.audio.Start(ains[ai]);
  for (int i = 0; i < 10; ++i) {
    Sleep(500);
    AudioStatus as = app.audio.Status();
    LogF("capturetest: audio active=%d err=\"%s\" peak %.3f queued %.0f ms -> %s", as.active, as.error.c_str(), as.peak,
         as.latencyMs, as.output.c_str());
    CaptureStatus cs = app.capture.Status();
    PipelineStats st = app.pipeline.Stats();
    LogF("capturetest: t=%.1fs opened=%d signal=%d err=\"%s\" cap %.1f fps, unique %.1f fps, %dx%d via %s, convert %.2f ms, diff %.2f",
         (i + 1) * 0.5, cs.opened, cs.signal, cs.error.c_str(), st.kvmFps, st.uniqueFps, st.decodedW, st.decodedH,
         st.decoderName.c_str(), st.decodeMs, st.lastDiff);
  }
  app.audio.Stop();
  app.capture.Stop();
  LogF("=== capture test done: %d frames ===", frames.load());
  return frames > 0 ? 0 : 1;
}

// Logs in with the remembered password and runs the GLKVM WebRTC audio session for 10 s.
int RunKvmAudioTest(App& app) {
  LogF("=== kvm audio test ===");
  Settings& s = GetSettings();
  if (!s.rememberPassword || s.passwordProtected.empty()) {
    LogF("kvmaudiotest: no remembered password; log in once with \"Remember password\" ticked");
    return 2;
  }
  std::string err;
  bool mismatch = false;
  app.kvm.SetPinnedCert(s.certPin);
  if (!app.kvm.Login(s.host, s.user, UnprotectString(s.passwordProtected), &err, &mismatch)) {
    LogF("kvmaudiotest: login failed: %s", err.c_str());
    return 3;
  }
  app.kvm.Start([](const uint8_t*, size_t, bool, double) {}, []() {});
  std::atomic<long long> frames{0};
  app.kvmPlayer.Start(48000, 2);
  app.kvm.StartAudio([&](const float* pcm, int n, int rate, int ch) {
    frames += n;
    app.kvmPlayer.Push(pcm, n, rate, ch);
  });
  for (int i = 0; i < 20; ++i) {
    Sleep(500);
    KvmStatus st = app.kvm.Status();
    AudioStatus as = app.kvmPlayer.Status();
    LogF("kvmaudiotest: t=%.1fs state=%s connected=%d err=\"%s\" samples=%lld peak %.3f queued %.0f ms -> %s",
         (i + 1) * 0.5, st.audioState.c_str(), st.audioConnected, st.audioError.c_str(), frames.load(), as.peak,
         as.latencyMs, as.output.c_str());
  }
  app.kvm.Stop();  // keeps the session token valid for the running app
  app.kvmPlayer.Stop();
  LogF("=== kvm audio test done: %lld samples ===", frames.load());
  return frames > 0 ? 0 : 1;
}

