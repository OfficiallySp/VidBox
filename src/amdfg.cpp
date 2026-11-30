#include "amdfg.h"
#include "common.h"

#include <windows.h>
#include <d3d11.h>

#include <cstdio>
#include <mutex>
#include <thread>

#include "amf/components/FRC.h"
#include "amf/core/Factory.h"

namespace {

// Named here rather than with AMF_DLL_NAME, which keys on MSVC's _M_AMD64.
#ifdef _WIN64
const wchar_t kAmfDll[] = L"amfrt64.dll";
#else
const wchar_t kAmfDll[] = L"amfrt32.dll";
#endif

std::once_flag g_once;
amf::AMFFactory* g_factory = nullptr;  // lives in the runtime DLL, which stays loaded
std::string g_status = "AMD AMF runtime not loaded";

std::string VersionText(amf_uint64 v) {
  char s[48];
  snprintf(s, sizeof(s), "%u.%u.%u", unsigned(AMF_GET_MAJOR_VERSION(v)), unsigned(AMF_GET_MINOR_VERSION(v)),
           unsigned(AMF_GET_SUBMINOR_VERSION(v)));
  return s;
}

void LoadAmf() {
  // The AMD driver installs the runtime in System32; don't pick up a copy from anywhere else.
  HMODULE dll = LoadLibraryExW(kAmfDll, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
  if (!dll) {
    g_status = "AMD AMF runtime not found (frame generation needs an AMD GPU with a current driver)";
    LogF("amf: amfrt64.dll not found (%lu)", GetLastError());
    return;
  }
  auto query = reinterpret_cast<AMFQueryVersion_Fn>(GetProcAddress(dll, AMF_QUERY_VERSION_FUNCTION_NAME));
  auto init = reinterpret_cast<AMFInit_Fn>(GetProcAddress(dll, AMF_INIT_FUNCTION_NAME));
  amf_uint64 runtime = 0;
  if (query) query(&runtime);
  AMF_RESULT r = init ? init(AMF_FULL_VERSION, &g_factory) : AMF_NOT_FOUND;
  if (r != AMF_OK || !g_factory) {
    g_factory = nullptr;
    g_status = "AMD AMF runtime " + VersionText(runtime) + " could not be initialized (update the AMD driver)";
    LogF("amf: AMFInit failed (%d), runtime %s, headers %s", int(r), VersionText(runtime).c_str(),
         VersionText(AMF_FULL_VERSION).c_str());
    FreeLibrary(dll);
    return;
  }
  g_status = "AMF runtime " + VersionText(runtime);
  LogF("amf: %s (headers %s)", g_status.c_str(), VersionText(AMF_FULL_VERSION).c_str());
}

}  // namespace

bool AmfInitLibrary() {
  std::call_once(g_once, LoadAmf);
  return g_factory != nullptr;
}

const std::string& AmfStatus() {
  AmfInitLibrary();
  return g_status;
}

// ------------------------------------------------------------------ AmdFrameGen

AmdFrameGen::~AmdFrameGen() { Shutdown(); }

void AmdFrameGen::Shutdown() {
  {
    GpuLock lock;  // FRC and its context use the immediate context
    if (frc_) {
      frc_->Terminate();
      frc_->Release();
      frc_ = nullptr;
    }
    if (context_) {
      context_->Terminate();
      context_->Release();
      context_ = nullptr;
    }
  }
  for (GpuImage& r : ring_) r.Free();
  out_.Free();
  ringNext_ = 0;
  lastId_ = 0;
  width_ = height_ = 0;
  quality_ = -1;
  misses_ = 0;
  broken_ = false;
  primed_ = false;
}

bool AmdFrameGen::Init(int width, int height, int quality, std::string* err) {
  Shutdown();
  auto fail = [&](const std::string& what, AMF_RESULT r) {
    if (err) *err = what + " (AMF error " + std::to_string(int(r)) + ")";
    LogF("amd fg: %s failed (%d)", what.c_str(), int(r));
    Shutdown();
    return false;
  };
  if (!UsingD3D11() || !GpuDevice()) {
    if (err) *err = "AMD frame generation runs on the D3D11 backend only";
    return false;
  }
  if (!AmfInitLibrary()) {
    if (err) *err = AmfStatus();
    return false;
  }
  for (GpuImage& r : ring_)
    if (!r.Alloc(width, height)) { if (err) *err = "Out of GPU memory"; Shutdown(); return false; }
  if (!out_.Alloc(width, height)) { if (err) *err = "Out of GPU memory"; Shutdown(); return false; }

  // No GpuLock here: the first FRC Init on a PC (and again after a driver update) compiles FRC's shaders, about 10 s on
  // a Radeon 8060S; later ones load them from the driver's shader cache in 20-60 ms. Holding the lock that long froze
  // the video. These calls don't use the immediate context: with another thread holding the device's D3D multithread
  // lock, each of them still ran without waiting (driver 32.0.32029, AMF 1.5.3). Run and Shutdown take the lock.
  double t0 = NowSec();
  AMF_RESULT r = g_factory->CreateContext(&context_);
  if (r != AMF_OK) return fail("Create AMF context", r);
  r = context_->InitDX11(GpuDevice(), amf::AMF_DX11_0);
  if (r != AMF_OK) return fail("Initialize AMF on the D3D11 device", r);
  r = g_factory->CreateComponent(context_, AMFFRC, &frc_);
  if (r != AMF_OK || !frc_) return fail("This AMD driver has no FRC component; update the driver", r);

  // Quality: motion search on downscaled frames (Performance), at full resolution (Balanced), with more search levels
  // (Quality). AMD recommends the extra levels from 1440p up.
  amf_int64 profile = (quality >= 2 || height > 1440) ? FRC_PROFILE_SUPER : FRC_PROFILE_HIGH;
  amf_int64 search = quality == 0 ? FRC_MV_SEARCH_PERFORMANCE : FRC_MV_SEARCH_NATIVE;
  r = frc_->SetProperty(AMF_FRC_ENGINE_TYPE, amf_int64(FRC_ENGINE_DX11));
  if (r != AMF_OK) return fail("Set FRC engine", r);
  // Only the in-between frames: the real ones come straight from the pipeline.
  r = frc_->SetProperty(AMF_FRC_MODE, amf_int64(FRC_ONLY_INTERPOLATED));
  if (r != AMF_OK) return fail("Set FRC mode", r);
  // Optional properties (older runtimes may not have them).
  struct { const wchar_t* name; amf::AMFVariant value; } opts[] = {
      {AMF_FRC_USE_FUTURE_FRAME, amf::AMFVariant(false)},  // a future frame would add another frame of latency
      {AMF_FRC_INDICATOR, amf::AMFVariant(false)},         // no debug square in the corner
      {AMF_FRC_ENABLE_FALLBACK, amf::AMFVariant(true)},    // blend when motion is uncertain, rather than repeat
      {AMF_FRC_PROFILE, amf::AMFVariant(profile)},
      {AMF_FRC_MV_SEARCH_MODE, amf::AMFVariant(search)},
  };
  for (auto& o : opts) {
    AMF_RESULT pr = frc_->SetProperty(o.name, static_cast<const amf::AMFVariantStruct&>(o.value));
    if (pr != AMF_OK) LogF("amd fg: FRC property %ls not set (%d)", o.name, int(pr));
  }
  r = frc_->Init(amf::AMF_SURFACE_RGBA, width, height);
  if (r != AMF_OK) return fail("Initialize FRC", r);

  width_ = width;
  height_ = height;
  quality_ = quality;
  LogF("amd fg: FRC %dx%d quality %d (profile %d, search %d) ready in %.0f ms, %s", width, height, quality,
       int(profile), int(search), (NowSec() - t0) * 1000, AmfStatus().c_str());
  return true;
}

// Queues a copy of `img` as FRC's next input. Caller holds GpuLock.
bool AmdFrameGen::Submit(const GpuImage& img) {
  GpuImage& slot = ring_[ringNext_];
  ringNext_ = (ringNext_ + 1) % kRing;
  GpuContext()->CopyResource(slot.tex, img.tex);
  amf::AMFSurface* s = nullptr;
  AMF_RESULT r = context_->CreateSurfaceFromDX11Native(slot.tex, &s, nullptr);
  if (r != AMF_OK || !s) {
    if (failures_++ < 5) LogF("amd fg: CreateSurfaceFromDX11Native failed (%d)", int(r));
    return false;
  }
  const amf_pts frame = AMF_SECOND / 60;  // nominal; FRC's output is the midpoint whatever the spacing
  s->SetPts(pts_);
  s->SetDuration(frame);
  pts_ += frame;
  r = frc_->SubmitInput(s);
  if (r == AMF_INPUT_FULL) {  // an old output is still queued
    DropOutputs();
    r = frc_->SubmitInput(s);
  }
  s->Release();
  if (r != AMF_OK && r != AMF_NEED_MORE_INPUT) {
    if (failures_++ < 5) LogF("amd fg: SubmitInput failed (%d)", int(r));
    return false;
  }
  return true;
}

// Polls for FRC's next output for up to waitSec. Caller holds GpuLock (released while waiting).
amf::AMFSurface* AmdFrameGen::Receive(double waitSec) {
  double until = NowSec() + waitSec;
  for (;;) {
    amf::AMFData* data = nullptr;
    AMF_RESULT r = frc_->QueryOutput(&data);
    if (data) {
      if (data->GetDataType() == amf::AMF_DATA_SURFACE) return static_cast<amf::AMFSurface*>(data);
      data->Release();
      continue;
    }
    if (r != AMF_OK && r != AMF_REPEAT && r != AMF_NEED_MORE_INPUT) {
      if (failures_++ < 5) LogF("amd fg: QueryOutput failed (%d)", int(r));
      return nullptr;
    }
    if (NowSec() >= until) return nullptr;
    GpuUnlock unlock;
    std::this_thread::yield();
  }
}

void AmdFrameGen::DropOutputs() {
  for (int i = 0; i < 8; ++i) {
    amf::AMFData* data = nullptr;
    frc_->QueryOutput(&data);
    if (!data) return;
    data->Release();
  }
}

const GpuImage* AmdFrameGen::Run(const GpuImage& prev, uint64_t prevId, const GpuImage& next, uint64_t nextId,
                                 float) {
  if (!Ready() || !prev.tex || !next.tex || prev.width != width_ || prev.height != height_ || next.width != width_ ||
      next.height != height_)
    return nullptr;
  GpuLock lock;
  DropOutputs();  // anything still queued belongs to an earlier pair
  if (lastId_ == 0 || lastId_ != prevId) {
    // FRC last saw some other frame (start, a dropped frame, a jump): restart its history at prev, so the next output
    // is between prev and next rather than between that frame and prev.
    frc_->Flush();
    lastId_ = 0;
    if (!Submit(prev)) return nullptr;
    DropOutputs();
    if (!primed_) {
      // After Init, FRC's first output is a copy of the frame before rather than a midpoint (seen on a Radeon 8060S,
      // AMF 1.5.3, at every quality). Giving it the first frame twice fixes that, at no cost afterwards.
      if (!Submit(prev)) return nullptr;
      DropOutputs();
      primed_ = true;
    }
  }
  lastId_ = 0;
  if (!Submit(next)) return nullptr;
  lastId_ = nextId;

  amf::AMFSurface* s = Receive(0.040);
  if (!s) {
    // FRC normally returns the frame right away. If it keeps returning nothing, stop asking (the caller shows real
    // frames) rather than waiting here every frame.
    if (++misses_ >= 12) {
      broken_ = true;
      LogF("amd fg: FRC returned no frames %d times in a row; frame generation stopped", misses_);
    }
    return nullptr;
  }
  misses_ = 0;
  if (s->GetMemoryType() != amf::AMF_MEMORY_DX11) s->Convert(amf::AMF_MEMORY_DX11);
  amf::AMFPlane* plane = s->GetPlaneAt(0);
  auto* tex = plane ? static_cast<ID3D11Texture2D*>(plane->GetNative()) : nullptr;
  bool ok = false;
  if (tex) {
    D3D11_TEXTURE2D_DESC d;
    tex->GetDesc(&d);
    amf_int64 index = 0;
    s->GetProperty(L"TextureArrayIndex", &index);  // set when the output is a slice of a texture array
    if (d.Format == DXGI_FORMAT_R8G8B8A8_UNORM || d.Format == DXGI_FORMAT_R8G8B8A8_TYPELESS) {
      D3D11_BOX box = {0, 0, 0, UINT(width_), UINT(height_), 1};
      GpuContext()->CopySubresourceRegion(out_.tex, 0, 0, 0, 0, tex,
                                          D3D11CalcSubresource(0, UINT(index), d.MipLevels), &box);
      ok = true;
    } else if (failures_++ < 5) {
      LogF("amd fg: unexpected FRC output format %d", int(d.Format));
    }
  }
  s->Release();
  return ok ? &out_ : nullptr;
}
