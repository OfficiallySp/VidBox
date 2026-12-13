// Platform-independent VidBox logic: source control, frame generation pacing, input forwarding and the test modes.
// Run by the VidBoxCore library (vidbox_api.cpp).
#include "app.h"
#include "common.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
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
  SecureZero(pass, sizeof(pass));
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
  if (app->view) app->view->SetButtonCapture(false);
}

void App::ReleaseMouseCapture() {
  if (!relativeCaptured) return;
  if (view) view->EndRelativeMouse();
  relativeCaptured = false;
  cursorHidden = false;
  ReleaseButtons(this);
}

static void CaptureRelativeMouse(App* app) {
  if (!app->view || !app->view->BeginRelativeMouse()) return;
  app->relativeCaptured = true;
  app->cursorHidden = true;
  app->Toast("Mouse captured. Press Ctrl+Alt to release.", 4.0);
}

void App::ReleaseAllInput() {
  kvm.ReleaseAllKeys();
  ReleaseButtons(this);
  ReleaseMouseCapture();
}

void App::SendKeyCombo(std::initializer_list<const char*> keys) {
  for (const char* k : keys) kvm.SendKey(k, true);
  SleepMs(30);
  std::vector<const char*> rev(keys);
  std::reverse(rev.begin(), rev.end());
  for (const char* k : rev) kvm.SendKey(k, false);
}

// ------------------------------------------------------------------ Frame generation presentation

static void EnsureFrameGen(App& app, int w, int h) {
  Settings& s = GetSettings();
  if (app.fgPending.valid() && app.fgPending.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
    auto fg = app.fgPending.get();
    if (fg && fg->Ready()) {
      app.fg = std::move(fg);
      app.pstats.fgState = "Active";
    } else {
      memcpy(app.fgFailKey, app.fgPendingKey, sizeof(app.fgFailKey));
      app.pstats.fgState = "Could not start frame generation (see vidbox.log)";
    }
  }
  int q = std::clamp(s.fgQuality, 0, 2);
  int key[3] = {w, h, q};
  if (app.fg && !app.fg->Ready()) {
    // The backend stopped producing frames (AMD FRC can): show real frames, and don't retry with the same settings.
    int failed[3] = {app.fg->Width(), app.fg->Height(), app.fg->Quality()};
    memcpy(app.fgFailKey, failed, sizeof(failed));
    app.fg.reset();
    app.pstats.fgState = "Could not run frame generation (see vidbox.log)";
  }
  if (app.fg && app.fg->Width() == w && app.fg->Height() == h && app.fg->Quality() == q) {
    app.pstats.fgState = "Active";
    return;
  }
  if (memcmp(key, app.fgFailKey, sizeof(key)) == 0) return;
  if (app.fgPending.valid()) return;
  app.fg.reset();
  memcpy(app.fgPendingKey, key, sizeof(key));
  app.pstats.fgState = "Preparing frame generation (the first run can take a minute)...";
  int dev = app.renderer.GpuDevice();
  GpuStream stream = app.renderStream;
  app.fgPending = std::async(std::launch::async, [=]() {
    gpu::SetDevice(dev);
    auto fg = std::make_unique<FrameGen>();
    std::string err;
    if (!fg->Init(w, h, q, stream, &err)) {
      LogF("frame generation init failed: %s", err.c_str());
      return std::unique_ptr<FrameGen>();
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

  // Without the backend's runtime (no NVIDIA SDK, no AMD driver on the D3D12 path) an enabled setting would only add
  // the pacing delay, so present as if it were off.
  bool fgPossible = VfxInitLibrary(nullptr);
  if (s.fgEnabled && !fgPossible) ps.fgState = "Could not start frame generation: not available on this GPU";

  if (!s.fgEnabled || !fgPossible) {
    // Lowest latency: always show the newest decoded frame.
    ps.addedLatencyMs = 0;
    ps.multiplier = 1;
    app.vclock = 0;
    Pipeline::Frame f;
    if (app.pipeline.PickLatest(&f)) {
      if (f.id != app.shownA || app.shownStep != -1) {
        if (app.renderer.UploadVideo(app.pipeline.SlotImage(f.slot), app.renderStream)) {
          gpu::Sync(app.renderStream);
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
  // A backend that only makes fixed steps (AMD FRC: the midpoint) sets the rate whatever the target.
  if (int fixed = VfxFrameGenFixedSteps()) M = fixed;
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
        app.fg->Run(app.pipeline.SlotImage(p.a.slot), p.a.id, app.pipeline.SlotImage(p.b.slot), p.b.id, tq, false);
    if (out) {
      ok = app.renderer.UploadVideo(*out, app.renderStream);
      gpu::Sync(app.renderStream);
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
    gpu::Sync(app.renderStream);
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

static constexpr int kWheelNotch = 120;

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

static void OnMouseButton(App* a, int index, bool down, int x, int y) {
  static const char* names[] = {"left", "right", "middle", "up", "down"};
  if (!MouseActive(a) || index < 0 || index > 4) return;
  unsigned bit = 1u << index;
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
    if (a->view) a->view->SetButtonCapture(true);
  } else if (a->buttonsDown & bit) {
    a->kvm.SendMouseButton(names[index], false);
    a->buttonsDown &= ~bit;
    if (!a->buttonsDown && !a->relativeCaptured && a->view) a->view->SetButtonCapture(false);
  }
}

static bool OnKey(App* a, const InputEvent& e) {
  if (a->screen != Screen::Main) return false;
  bool down = e.type == InputEvent::Type::KeyDown;
  if (e.code && strcmp(e.code, "F11") == 0) {
    if (down && !e.repeat && a->onToggleFullscreen) a->onToggleFullscreen();
    return true;
  }
  if (a->relativeCaptured && down && e.ctrl && e.alt) {
    a->kvm.ReleaseAllKeys();
    a->ReleaseMouseCapture();
    a->Toast("Mouse released");
    return true;
  }
  if (a->CaptureMode() || !GetSettings().keyboardEnabled) return false;
  if (!e.code) return false;
  a->kvm.SendKey(e.code, down);
  return true;
}

static void OnWheel(App* a, int delta, bool horizontal, int x, int y) {
  if (!MouseActive(a)) return;
  if (!a->relativeCaptured && !InVideo(a, x, y)) return;
  const Settings& s = GetSettings();
  a->wheelAccum += delta;
  while (std::abs(a->wheelAccum) >= kWheelNotch) {
    int sign = a->wheelAccum > 0 ? 1 : -1;
    int v = sign * s.scrollRate * (s.reverseScroll ? -1 : 1);
    if (horizontal) a->kvm.SendWheel(-v, 0);
    else a->kvm.SendWheel(0, v);
    a->wheelAccum -= sign * kWheelNotch;
  }
}

bool App::OnInput(const InputEvent& e) {
  using T = InputEvent::Type;
  switch (e.type) {
    case T::KeyDown:
    case T::KeyUp:
      return OnKey(this, e);
    case T::MouseMove:
      mouseX = e.x;
      mouseY = e.y;
      if (MouseActive(this) && status.mouseAbsolute && !relativeCaptured && (buttonsDown || InVideo(this, e.x, e.y)))
        MapAbsolute(this, e.x, e.y);
      UpdateCursor();
      return false;
    case T::ButtonDown:
    case T::ButtonUp:
      OnMouseButton(this, e.button, e.type == T::ButtonDown, e.x, e.y);
      return false;
    case T::Wheel:
      if (e.wheelY) OnWheel(this, e.wheelY, false, e.x, e.y);
      if (e.wheelX) OnWheel(this, e.wheelX, true, e.x, e.y);
      return false;
    case T::RawMotion:
      if (relativeCaptured) {
        double k = GetSettings().relativeSense / 10.0;
        int dx = int(std::lround(e.dx * k)), dy = int(std::lround(e.dy * k));
        if (dx || dy) kvm.SendMouseRelative(dx, dy);
      }
      return false;
    case T::FocusLost:
      ReleaseAllInput();
      return false;
  }
  return false;
}

void App::UpdateCursor() {
  bool hide = screen == Screen::Main && !CaptureMode() && !GetSettings().showCursor && status.mouseAbsolute &&
              !relativeCaptured && InVideo(this, mouseX, mouseY);
  if (hide == cursorHideState || !view) return;
  cursorHideState = hide;
  view->SetCursorHidden(hide);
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
  UpdateCursor();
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

// Reads one pixel of a GPU image.
static bool ReadPixel(const GpuImage& img, int x, int y, GpuStream st, unsigned char px[4]) {
  return gpu::Copy1D(px, img.ptr + size_t(y) * img.pitch + size_t(x) * 4, 4, gpu::Copy::DeviceToHost, st) &&
         gpu::Sync(st);
}

// The conversion kernels and the frame difference against known values. Returns the number of failures.
static int SelfTestKernels(GpuStream st) {
  int failures = 0;
  auto expect = [&](const char* what, const GpuImage& img, int x, int y, int r, int g, int b) {
    unsigned char px[4] = {};
    bool read = ReadPixel(img, x, y, st, px);
    bool ok = read && std::abs(px[0] - r) <= 2 && std::abs(px[1] - g) <= 2 && std::abs(px[2] - b) <= 2;
    LogF("selftest: %-34s %s (got %u,%u,%u, want %d,%d,%d)", what, ok ? "ok" : "FAILED", px[0], px[1], px[2], r, g, b);
    if (!ok) ++failures;
  };
  // Host bytes into GPU memory (freed by the caller).
  auto upload = [&](const std::vector<uint8_t>& buf) {
    auto* d = static_cast<uint8_t*>(gpu::Alloc(buf.size()));
    if (d && !gpu::Copy1D(d, buf.data(), buf.size(), gpu::Copy::HostToDevice, st)) {
      gpu::Free(d);
      d = nullptr;
    }
    if (!d) ++failures;
    return d;
  };

  // NV12, limited range: left half white (Y 235), right half black (Y 16), neutral chroma.
  {
    const int W = 64, H = 32;
    std::vector<uint8_t> buf(size_t(W) * H * 3 / 2, 128);
    for (int y = 0; y < H; ++y)
      for (int x = 0; x < W; ++x) buf[size_t(y) * W + x] = x < W / 2 ? 235 : 16;
    GpuImage img;
    uint8_t* d = upload(buf);
    if (d && img.Alloc(W, H)) {
      LaunchNv12ToRgba(d, W, d + size_t(W) * H, W, img, ColorParams{true, false}, st);
      expect("NV12 limited white", img, 4, 4, 255, 255, 255);
      expect("NV12 limited black", img, W - 4, 4, 0, 0, 0);
    }
    if (d) gpu::Free(d);
    img.Free();
  }
  // YUY2, BT.709 limited range red (Y 63, Cb 102, Cr 240).
  {
    const int W = 16, H = 8;
    std::vector<uint8_t> buf(size_t(W) * 2 * H);
    for (size_t i = 0; i < buf.size(); i += 4) { buf[i] = 63; buf[i + 1] = 102; buf[i + 2] = 63; buf[i + 3] = 240; }
    GpuImage img;
    uint8_t* d = upload(buf);
    if (d && img.Alloc(W, H)) {
      LaunchPacked422ToRgba(d, W * 2, false, img, ColorParams{true, false}, st);
      expect("YUY2 BT.709 red", img, 5, 3, 255, 1, 0);
    }
    if (d) gpu::Free(d);
    img.Free();
  }
  // Bottom-up BGRX: the first row in memory is the bottom of the picture.
  {
    const int W = 8, H = 4;
    std::vector<uint8_t> buf(size_t(W) * 4 * H, 0);
    for (int x = 0; x < W; ++x) { buf[size_t(x) * 4 + 0] = 255; buf[size_t(x) * 4 + 3] = 255; }  // memory row 0: blue
    GpuImage img;
    uint8_t* d = upload(buf);
    if (d && img.Alloc(W, H)) {
      LaunchBgraToRgba(d, W * 4, true, img, st);
      expect("BGRX bottom-up (bottom row blue)", img, 2, H - 1, 0, 0, 255);
      expect("BGRX bottom-up (top row black)", img, 2, 0, 0, 0, 0);
    }
    if (d) gpu::Free(d);
    img.Free();
  }
  // Repeated-frame detection: identical images, then 40 vs 200 (a luma difference of 160 everywhere).
  {
    const int W = 1920, H = 1080;
    GpuImage a, b;
    auto* dDiff = static_cast<unsigned long long*>(gpu::Alloc(sizeof(unsigned long long) * 2));
    if (dDiff && a.Alloc(W, H) && b.Alloc(W, H)) {
      gpu::Memset2D(a.ptr, a.pitch, 40, size_t(W) * 4, H, st);
      gpu::Memset2D(b.ptr, b.pitch, 200, size_t(W) * 4, H, st);
      unsigned long long r[2] = {1, 1};
      int n = LaunchFrameDiff(a, a, dDiff, st);
      gpu::Copy1D(r, dDiff, sizeof(r), gpu::Copy::DeviceToHost, st);
      gpu::Sync(st);
      bool same = n > 0 && r[0] == 0 && r[1] == 0;
      n = LaunchFrameDiff(a, b, dDiff, st);
      gpu::Copy1D(r, dDiff, sizeof(r), gpu::Copy::DeviceToHost, st);
      gpu::Sync(st);
      bool diff = n > 0 && r[0] == 160ull * unsigned(n) && r[1] == unsigned(n);
      LogF("selftest: frame difference                 %s (%d samples, sum %llu, changed %llu)",
           same && diff ? "ok" : "FAILED", n, r[0], r[1]);
      if (!same || !diff) ++failures;
    } else {
      LogF("selftest: frame difference                 FAILED (out of GPU memory)");
      ++failures;
    }
    if (dDiff) gpu::Free(dDiff);
    a.Free();
    b.Free();
  }
  return failures;
}

int RunSelfTest(App& app) {
  LogF("=== self test ===");
  int dev = app.renderer.GpuDevice();
  gpu::SetDevice(dev);
  GpuStream st = app.renderStream;
  LogF("selftest: %s on %s, GPU backend %s", PlatformName(), app.renderer.AdapterName().c_str(), gpu::BackendName());
  int failures = SelfTestKernels(st);
  const int W = 1920, H = 1080;
  GpuImage a, b;
  a.Alloc(W, H);
  b.Alloc(W, H);
  gpu::Memset2D(a.ptr, a.pitch, 40, size_t(W) * 4, H, st);
  gpu::Memset2D(b.ptr, b.pitch, 200, size_t(W) * 4, H, st);
  gpu::Sync(st);

  bool vfx = VfxInitLibrary(nullptr);
  if (!vfx) LogF("selftest: no frame generation backend (frame generation and super resolution skipped)");
  else LogF("selftest: frame generation backend %s", VfxBackendName());
  int fixed = VfxFrameGenFixedSteps();
  for (int q = 0; vfx && q <= 2; ++q) {
    FrameGen fg;
    std::string err;
    double t0 = NowSec();
    if (!fg.Init(W, H, q, st, &err)) { LogF("selftest: FrameGen q%d init FAILED: %s", q, err.c_str()); ++failures; continue; }
    LogF("selftest: FrameGen q%d init %.0f ms", q, (NowSec() - t0) * 1000);
    // Consecutive frames as the presentation loop feeds them: frame k (id k + 1) is a for even k, b for odd k, and
    // each run interpolates frame k -> k + 1. The first 5 runs are a warm-up.
    const int warmup = 5, N = 60;
    const GpuImage* out = nullptr;
    int produced = 0;
    for (int k = 0; k < warmup + N; ++k) {
      if (k == warmup) {
        gpu::Sync(st);
        t0 = NowSec();
      }
      float t = fixed ? 1.0f / float(fixed) : float(k % 9 + 1) / 10.0f;
      out = fg.Run(k & 1 ? b : a, uint64_t(k) + 1, k & 1 ? a : b, uint64_t(k) + 2, t, false);
      if (out && k >= warmup) ++produced;
      if (k < warmup) gpu::Sync(st);
    }
    gpu::Sync(st);
    double ms = (NowSec() - t0) * 1000 / N;
    unsigned char px[4] = {};
    if (out) ReadPixel(*out, W / 2, H / 2, st, px);
    LogF("selftest: FrameGen q%d 1080p: %.2f ms/frame (max %.0f fps), %d/%d generated, mid pixel %u,%u,%u", q, ms,
         1000 / ms, produced, N, px[0], px[1], px[2]);
    if (produced < N) ++failures;
  }

  // NVIDIA: three representative VSR modes. Other backends: their own modes.
  std::vector<int> modes;
  if (!vfx || !VfxHasSuperRes()) {
    if (vfx) LogF("selftest: no super resolution on %s (skipped)", VfxBackendName());
  } else if (kVsrModeCount > 10) {
    modes = {3, 21, 23};
  } else {
    for (int i = 0; i < kVsrModeCount; ++i) modes.push_back(kVsrModes[i].value);
  }
  for (int m : modes) {
    SuperRes sr;
    std::string err;
    if (!sr.Init(W, H, 2560, 1440, m, st, &err)) { LogF("selftest: SR mode %d init FAILED: %s", m, err.c_str()); ++failures; continue; }
    GpuImage o;
    o.Alloc(sr.OutWidth(), sr.OutHeight());
    for (int i = 0; i < 3; ++i) sr.Run(a, o);
    gpu::Sync(st);
    double t0 = NowSec();
    for (int i = 0; i < 30; ++i) sr.Run(a, o);
    gpu::Sync(st);
    LogF("selftest: SR mode %d 1080p->%dx%d: %.2f ms/frame", m, sr.OutWidth(), sr.OutHeight(),
         (NowSec() - t0) * 1000 / 30);
  }

  // Renderer: GPU image -> display texture -> draw -> present, on the (hidden) video view.
  {
    app.renderer.Resize(1280, 720);
    int uploads = 0, presents = 0;
    double t0 = NowSec();
    const int N = 60;
    for (int i = 0; i < N; ++i) {
      if (app.renderer.UploadVideo(i & 1 ? b : a, st)) ++uploads;
      app.renderer.BeginFrame(0.0f, 0.0f, 0.0f);
      app.renderer.DrawVideo(0, 0, 1280, 720);
      if (app.renderer.Present(false) != Renderer::PresentResult::Error) ++presents;
    }
    gpu::Sync(st);
    LogF("selftest: renderer %d/%d uploads, %d/%d presents, %.2f ms/frame", uploads, N, presents, N,
         (NowSec() - t0) * 1000 / N);
    if (uploads != N || presents != N) ++failures;
    app.renderer.ClearVideo();
  }

  // DLSS Neural Rendering: only when this build has it and the user has supplied the runtime.
  if (!NrCompiledIn()) {
    LogF("selftest: DLSS NR not in this build (skipped)");
  } else if (gpu::ActiveBackend() != gpu::Backend::Cuda) {
    LogF("selftest: DLSS NR needs the CUDA path (skipped)");
  } else if (!NrRuntimePresent()) {
    LogF("selftest: DLSS NR skipped: no nvngx_dlssnr.dll in %s", NrRuntimeDir().c_str());
  } else {
    const int sizes[][2] = {{W, H}, {2560, 1440}, {3840, 2160}};
    for (auto& sz : sizes) {
      NeuralRender nr;
      std::string err;
      double t0 = NowSec();
      if (!nr.Init(sz[0], sz[1], 3, st, &err)) { LogF("selftest: DLSS NR init FAILED: %s", err.c_str()); ++failures; break; }
      LogF("selftest: DLSS NR %dx%d init %.0f ms", sz[0], sz[1], (NowSec() - t0) * 1000);
      GpuImage in, o;
      in.Alloc(sz[0], sz[1]);
      o.Alloc(sz[0], sz[1]);
      gpu::Memset2D(in.ptr, in.pitch, 90, size_t(sz[0]) * 4, sz[1], st);
      NrParams np;
      bool ok = true;
      for (int i = 0; i < 3; ++i) ok = nr.Run(in, o, np, true) && ok;  // warm up
      gpu::Sync(st);
      t0 = NowSec();
      for (int i = 0; i < 20; ++i) ok = nr.Run(in, o, np, true) && ok;
      gpu::Sync(st);
      double ms = (NowSec() - t0) * 1000 / 20;
      unsigned char px[4] = {};
      gpu::Copy1D(px, o.ptr + (sz[1] / 2) * o.pitch + (sz[0] / 2) * 4, 4, gpu::Copy::DeviceToHost, st);
      gpu::Sync(st);
      LogF("selftest: DLSS NR %dx%d: %.2f ms/frame%s, mid pixel 90,90,90 -> %u,%u,%u", sz[0], sz[1], ms,
           ok ? "" : " (Run FAILED)", px[0], px[1], px[2]);
      if (!ok) ++failures;
    }
  }
  a.Free();
  b.Free();
  LogF("=== self test done, %d failure(s)%s ===", failures, vfx ? "" : ", no frame generation backend");
  return failures ? 1 : vfx ? 0 : 2;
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
    SleepMs(500);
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
    SleepMs(500);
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

