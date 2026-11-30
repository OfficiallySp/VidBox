// audio.h on miniaudio (Linux: PulseAudio/PipeWire or ALSA; macOS: CoreAudio).
//
// Same behaviour as the WASAPI backend: the capture card's input is queued and played on the default output with
// a steady latency (plus the frame generation delay), and the GLKVM's network audio is played through a jitter
// buffer. The queues live here; miniaudio's callbacks only move samples in and out of them.
#define MA_NO_DECODING
#define MA_NO_ENCODING
#define MA_NO_GENERATION
#define MA_NO_RESOURCE_MANAGER
#define MA_NO_NODE_GRAPH
#define MA_NO_ENGINE
#define MINIAUDIO_IMPLEMENTATION
#include "miniaudio.h"

#include "audio.h"
#include "common.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <deque>

#ifdef __APPLE__
// capture_avf.mm: asks for microphone access (needed to read a capture card's audio input). False if denied.
bool MacRequestMicrophoneAccess();
#endif

namespace {

constexpr double kBaseLatencyMs = 40.0;     // queue kept between the card and the speakers
constexpr double kSlackMs = 30.0;           // drift allowed before dropping / padding
constexpr double kNetBaseLatencyMs = 60.0;  // network audio arrives in 20 ms bursts with jitter

ma_context* Context() {
  static ma_context ctx;
  static bool ok = [] {
    ma_result r = ma_context_init(nullptr, 0, nullptr, &ctx);
    if (r != MA_SUCCESS) LogF("audio: miniaudio context failed (%s)", ma_result_description(r));
    else LogF("audio: backend %s", ma_get_backend_name(ctx.backend));
    return r == MA_SUCCESS;
  }();
  return ok ? &ctx : nullptr;
}

std::string DefaultOutputName() {
  ma_context* ctx = Context();
  if (!ctx) return "Default output";
  ma_device_info* out = nullptr;
  ma_uint32 nOut = 0;
  if (ma_context_get_devices(ctx, &out, &nOut, nullptr, nullptr) != MA_SUCCESS) return "Default output";
  for (ma_uint32 i = 0; i < nOut; ++i)
    if (out[i].isDefault) return out[i].name;
  return nOut ? out[0].name : "Default output";
}

bool FindInput(const std::string& name, ma_device_id* id) {
  ma_context* ctx = Context();
  if (!ctx) return false;
  ma_device_info* in = nullptr;
  ma_uint32 nIn = 0;
  if (ma_context_get_devices(ctx, nullptr, nullptr, &in, &nIn) != MA_SUCCESS) return false;
  for (ma_uint32 i = 0; i < nIn; ++i)
    if (name == in[i].name) { *id = in[i].id; return true; }
  return false;
}

// Interleaved float samples queued for playback, with drift control: holds the queue near `target` frames.
struct Fifo {
  std::mutex mu;
  std::deque<float> q;
  int channels = 2;
  bool rebuffer = true;   // after an underrun, wait until the target is queued again

  // Playback side: fills `out` with `frames` frames. Returns frames that were real audio.
  void Pull(float* out, ma_uint32 frames, size_t target, size_t slack, bool streaming) {
    std::lock_guard<std::mutex> l(mu);
    size_t have = q.size() / channels;
    if (have > target + slack) {  // too much queued (clock drift): drop the oldest
      q.erase(q.begin(), q.begin() + (have - target) * channels);
      have = target;
    }
    if (rebuffer) {
      if (have >= target || !streaming) rebuffer = false;
      else { memset(out, 0, size_t(frames) * channels * sizeof(float)); return; }
    }
    size_t n = std::min<size_t>(have, frames);
    std::copy(q.begin(), q.begin() + n * channels, out);
    q.erase(q.begin(), q.begin() + n * channels);
    if (n < frames) {
      memset(out + n * channels, 0, (frames - n) * channels * sizeof(float));
      if (streaming) rebuffer = true;  // underrun: build the queue back up before playing on
    }
  }

  void Push(const float* s, size_t frames, size_t cap) {
    std::lock_guard<std::mutex> l(mu);
    if ((q.size() / channels) + frames > cap) q.clear();  // a stalled output must not grow the queue forever
    q.insert(q.end(), s, s + frames * channels);
  }

  size_t Frames() {
    std::lock_guard<std::mutex> l(mu);
    return q.size() / channels;
  }

  void Clear() {
    std::lock_guard<std::mutex> l(mu);
    q.clear();
    rebuffer = true;
  }
};

// One RunOnce's devices and callback state.
struct Session {
  Fifo fifo;
  std::atomic<double> targetMs{40};
  double slackMs = kSlackMs;
  int rate = 48000;
  std::atomic<float> peak{0};
  std::atomic<double> lastInput{0};
  std::atomic<bool> lost{false};
  std::atomic<double> lastPush{0};
  bool network = false;
};

void OnNotification(const ma_device_notification* n) {
  auto* s = static_cast<Session*>(n->pDevice->pUserData);
  if (n->type == ma_device_notification_type_stopped || n->type == ma_device_notification_type_rerouted)
    s->lost = true;
}

void CaptureCallback(ma_device* dev, void*, const void* input, ma_uint32 frames) {
  auto* s = static_cast<Session*>(dev->pUserData);
  const float* in = static_cast<const float*>(input);
  size_t n = size_t(frames) * s->fifo.channels;
  float pk = 0;
  for (size_t i = 0; i < n; ++i) pk = std::max(pk, std::fabs(in[i]));
  s->peak = std::max(s->peak.load() * 0.85f, pk);
  if (pk > 0.002f) s->lastInput = NowSec();
  s->fifo.Push(in, frames, size_t(s->rate) * 2);
}

void PlaybackCallback(ma_device* dev, void* output, const void*, ma_uint32 frames) {
  auto* s = static_cast<Session*>(dev->pUserData);
  size_t target = size_t(s->targetMs.load() * s->rate / 1000.0);
  size_t slack = size_t(s->slackMs * s->rate / 1000.0);
  bool streaming = !s->network || (s->lastPush > 0 && NowSec() - s->lastPush < 0.5);
  s->fifo.Pull(static_cast<float*>(output), frames, target, slack, streaming);
}

}  // namespace

// ------------------------------------------------------------------ AudioPassthrough

std::vector<AudioDevice> AudioPassthrough::ListInputs() {
  std::vector<AudioDevice> out;
  ma_context* ctx = Context();
  if (!ctx) return out;
  ma_device_info* in = nullptr;
  ma_uint32 nIn = 0;
  if (ma_context_get_devices(ctx, nullptr, nullptr, &in, &nIn) != MA_SUCCESS) return out;
  for (ma_uint32 i = 0; i < nIn; ++i) {
    std::string name = in[i].name;
    // ALSA lists every plugin (dmix, surround51, ...) as a device; they are never a capture card.
    if (name.empty()) continue;
    out.push_back({name, name});
  }
  return out;
}

void AudioPassthrough::SetError(const std::string& e) {
  std::lock_guard<std::mutex> l(mu_);
  if (status_.error != e && !e.empty()) LogF("audio: %s", e.c_str());
  status_.error = e;
  status_.active = false;
}

void AudioPassthrough::Start(const AudioDevice& input) {
  Stop();
  stopRequested_ = false;
  {
    std::lock_guard<std::mutex> l(mu_);
    status_ = AudioStatus();
    status_.running = true;
    status_.input = input.name;
  }
  running_ = true;
  thread_ = std::thread(&AudioPassthrough::Thread, this, input);
}

void AudioPassthrough::Stop() {
  stopRequested_ = true;
  if (thread_.joinable()) thread_.join();
  running_ = false;
  std::lock_guard<std::mutex> l(mu_);
  status_.running = false;
  status_.active = false;
}

AudioStatus AudioPassthrough::Status() {
  std::lock_guard<std::mutex> l(mu_);
  return status_;
}

void AudioPassthrough::Thread(AudioDevice input) {
  LogF("audio: input \"%s\"", input.name.c_str());
#ifdef __APPLE__
  if (!MacRequestMicrophoneAccess()) {
    SetError("macOS blocked microphone access, which VidBox needs for the capture card's audio. Allow it in "
             "System Settings > Privacy & Security > Microphone.");
  }
#endif
  while (RunOnce(input)) {
    // Device lost or not ready (unplugged, default output changed): try again shortly.
    for (int i = 0; i < 20 && !stopRequested_; ++i) SleepMs(50);
    if (stopRequested_) break;
  }
}

bool AudioPassthrough::RunOnce(const AudioDevice& input) {
  ma_context* ctx = Context();
  if (!ctx) { SetError("No audio system is available."); return true; }
  ma_device_id inId;
  if (!FindInput(input.id, &inId)) { SetError("The capture card's audio input isn't connected."); return true; }

  Session s;
  ma_device cap, ren;
  ma_device_config cc = ma_device_config_init(ma_device_type_capture);
  cc.capture.pDeviceID = &inId;
  cc.capture.format = ma_format_f32;
  cc.capture.channels = 0;  // the device's own
  cc.sampleRate = 0;
  cc.periodSizeInMilliseconds = 10;
  cc.dataCallback = CaptureCallback;
  cc.notificationCallback = OnNotification;
  cc.pUserData = &s;
  ma_result r = ma_device_init(ctx, &cc, &cap);
  if (r != MA_SUCCESS) { SetError(std::string("Could not open the audio input (") + ma_result_description(r) + ")."); return true; }
  s.rate = int(cap.sampleRate);
  s.fifo.channels = int(cap.capture.channels);

  ma_device_config rc = ma_device_config_init(ma_device_type_playback);
  rc.playback.format = ma_format_f32;
  rc.playback.channels = cap.capture.channels;
  rc.sampleRate = cap.sampleRate;  // miniaudio resamples to the output's rate
  rc.periodSizeInMilliseconds = 10;
  rc.dataCallback = PlaybackCallback;
  rc.notificationCallback = OnNotification;
  rc.pUserData = &s;
  r = ma_device_init(ctx, &rc, &ren);
  if (r != MA_SUCCESS) {
    ma_device_uninit(&cap);
    SetError(std::string("Could not open the audio output (") + ma_result_description(r) + ").");
    return true;
  }
  std::string outName = DefaultOutputName();
  s.targetMs = kBaseLatencyMs + std::clamp(extraDelayMs_.load(), 0.0, 500.0);
  if ((r = ma_device_start(&cap)) != MA_SUCCESS || (r = ma_device_start(&ren)) != MA_SUCCESS) {
    ma_device_uninit(&ren);
    ma_device_uninit(&cap);
    SetError(std::string("Could not start the audio devices (") + ma_result_description(r) + ").");
    return true;
  }
  {
    std::lock_guard<std::mutex> l(mu_);
    status_.active = true;
    status_.error.clear();
    status_.output = outName;
    status_.sampleRate = s.rate;
    status_.channels = s.fifo.channels;
  }
  LogF("audio: %s -> %s, %d Hz %d ch", input.name.c_str(), outName.c_str(), s.rate, s.fifo.channels);

  const double openedAt = NowSec();
  s.lastInput = openedAt;
  bool silenceLogged = false;
  float lastVol = -1;
  bool keepGoing = true;
  while (!stopRequested_) {
    if (s.lost) {
      SetError("The audio device changed or was disconnected; reconnecting...");
      break;
    }
    s.targetMs = kBaseLatencyMs + std::clamp(extraDelayMs_.load(), 0.0, 500.0);
    float v = muted_ ? 0.0f : std::clamp(volume_.load(), 0.0f, 1.0f);
    if (v != lastVol) { ma_device_set_master_volume(&ren, v); lastVol = v; }
    double now = NowSec();
    double silent = now - s.lastInput.load();
    if (!silenceLogged && silent > 5.0) {
      silenceLogged = true;
      LogF("audio: %s has delivered only digital silence for 5 s", input.name.c_str());
    }
    if (silent < 1.0) silenceLogged = false;
    {
      std::lock_guard<std::mutex> l(mu_);
      status_.peak = s.peak;
      status_.latencyMs = double(s.fifo.Frames()) * 1000.0 / s.rate + 10.0;
      status_.silentSec = silent;
    }
    SleepMs(50);
  }
  if (stopRequested_) keepGoing = false;
  ma_device_uninit(&ren);
  ma_device_uninit(&cap);
  std::lock_guard<std::mutex> l(mu_);
  status_.active = false;
  return keepGoing;
}

// ------------------------------------------------------------------ PcmPlayer

void PcmPlayer::SetError(const std::string& e) {
  std::lock_guard<std::mutex> l(mu_);
  if (status_.error != e && !e.empty()) LogF("audio out: %s", e.c_str());
  status_.error = e;
  status_.active = false;
}

void PcmPlayer::Start(int rate, int channels) {
  Stop();
  rate_ = rate;
  channels_ = channels;
  stopRequested_ = false;
  {
    std::lock_guard<std::mutex> l(fifoMu_);
    fifo_.clear();
    pushPeak_ = 0;
    lastPush_ = 0;
  }
  {
    std::lock_guard<std::mutex> l(mu_);
    status_ = AudioStatus();
    status_.running = true;
    status_.sampleRate = rate;
    status_.channels = channels;
  }
  running_ = true;
  thread_ = std::thread(&PcmPlayer::Thread, this);
}

void PcmPlayer::Stop() {
  stopRequested_ = true;
  if (thread_.joinable()) thread_.join();
  running_ = false;
  std::lock_guard<std::mutex> l(mu_);
  status_.running = false;
  status_.active = false;
}

void PcmPlayer::Push(const float* s, int frames, int rate, int channels) {
  if (!running_ || rate != rate_ || channels != channels_ || frames <= 0) return;
  size_t n = size_t(frames) * channels;
  float pk = 0;
  for (size_t i = 0; i < n; ++i) pk = std::max(pk, std::fabs(s[i]));
  std::lock_guard<std::mutex> l(fifoMu_);
  // Never let a stalled output grow the queue without bound (2 s).
  if (fifo_.size() + n > size_t(rate_) * channels_ * 2) fifo_.clear();
  fifo_.insert(fifo_.end(), s, s + n);
  pushPeak_ = std::max(pushPeak_, pk);
  lastPush_ = NowSec();
}

AudioStatus PcmPlayer::Status() {
  std::lock_guard<std::mutex> l(mu_);
  return status_;
}

void PcmPlayer::Thread() {
  while (RunOnce()) {
    for (int i = 0; i < 20 && !stopRequested_; ++i) SleepMs(50);
    if (stopRequested_) break;
  }
}

namespace {
struct PlayerSession {
  PcmPlayer* player;
  std::mutex* fifoMu;
  std::vector<float>* fifo;
  const double* lastPush;
  int rate, channels;
  std::atomic<double> targetMs{60};
  std::atomic<bool> lost{false};
  bool rebuffer = true;
};

void PlayerNotification(const ma_device_notification* n) {
  auto* s = static_cast<PlayerSession*>(n->pDevice->pUserData);
  if (n->type == ma_device_notification_type_stopped || n->type == ma_device_notification_type_rerouted)
    s->lost = true;
}

void PlayerCallback(ma_device* dev, void* output, const void*, ma_uint32 frames) {
  auto* s = static_cast<PlayerSession*>(dev->pUserData);
  float* out = static_cast<float*>(output);
  const int ch = s->channels;
  size_t target = size_t(s->targetMs.load() * s->rate / 1000.0);
  size_t slack = size_t(kSlackMs * s->rate / 1000.0);
  std::lock_guard<std::mutex> l(*s->fifoMu);
  std::vector<float>& q = *s->fifo;
  bool streaming = *s->lastPush > 0 && NowSec() - *s->lastPush < 0.5;
  size_t have = q.size() / ch;
  if (have > target + slack) {
    q.erase(q.begin(), q.begin() + (have - target) * ch);
    have = target;
  }
  if (s->rebuffer) {
    if (have >= target || !streaming) s->rebuffer = false;
    else { memset(out, 0, size_t(frames) * ch * sizeof(float)); return; }
  }
  size_t n = std::min<size_t>(have, frames);
  std::copy(q.begin(), q.begin() + n * ch, out);
  q.erase(q.begin(), q.begin() + n * ch);
  if (n < frames) {
    memset(out + n * ch, 0, (frames - n) * ch * sizeof(float));
    if (streaming) s->rebuffer = true;
  }
}
}  // namespace

bool PcmPlayer::RunOnce() {
  ma_context* ctx = Context();
  if (!ctx) { SetError("No audio system is available."); return true; }
  PlayerSession s{this, &fifoMu_, &fifo_, &lastPush_, rate_, channels_};
  ma_device dev;
  ma_device_config c = ma_device_config_init(ma_device_type_playback);
  c.playback.format = ma_format_f32;
  c.playback.channels = ma_uint32(channels_);
  c.sampleRate = ma_uint32(rate_);
  c.periodSizeInMilliseconds = 10;
  c.dataCallback = PlayerCallback;
  c.notificationCallback = PlayerNotification;
  c.pUserData = &s;
  ma_result r = ma_device_init(ctx, &c, &dev);
  if (r != MA_SUCCESS) { SetError(std::string("Could not open the audio output (") + ma_result_description(r) + ")."); return true; }
  s.targetMs = kNetBaseLatencyMs + std::clamp(extraDelayMs_.load(), 0.0, 500.0);
  if ((r = ma_device_start(&dev)) != MA_SUCCESS) {
    ma_device_uninit(&dev);
    SetError(std::string("Could not start the audio output (") + ma_result_description(r) + ").");
    return true;
  }
  std::string outName = DefaultOutputName();
  {
    std::lock_guard<std::mutex> l(mu_);
    status_.active = true;
    status_.error.clear();
    status_.output = outName;
  }
  LogF("audio out: %s, %d Hz %d ch", outName.c_str(), rate_, channels_);
  float lastVol = -1, peak = 0;
  bool keepGoing = true;
  while (!stopRequested_) {
    if (s.lost) { SetError("The audio output changed; reconnecting..."); break; }
    s.targetMs = kNetBaseLatencyMs + std::clamp(extraDelayMs_.load(), 0.0, 500.0);
    float v = muted_ ? 0.0f : std::clamp(volume_.load(), 0.0f, 1.0f);
    if (v != lastVol) { ma_device_set_master_volume(&dev, v); lastVol = v; }
    double queuedMs;
    float pk;
    {
      std::lock_guard<std::mutex> l(fifoMu_);
      queuedMs = double(fifo_.size() / channels_) * 1000.0 / rate_ + 10.0;
      pk = pushPeak_;
      pushPeak_ = 0;
    }
    peak = std::max(peak * 0.9f, pk);
    {
      std::lock_guard<std::mutex> l(mu_);
      status_.peak = peak;
      status_.latencyMs = queuedMs;
    }
    SleepMs(50);
  }
  if (stopRequested_) keepGoing = false;
  ma_device_uninit(&dev);
  std::lock_guard<std::mutex> l(mu_);
  status_.active = false;
  return keepGoing;
}
