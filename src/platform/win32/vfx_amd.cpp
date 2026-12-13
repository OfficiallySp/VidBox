// The vfx.h backend on AMD's Advanced Media Framework, for the Windows D3D12 path (vfx_backend.h): FRC (frame rate
// conversion), the video frame interpolation behind AMD Fluid Motion Video. Its runtime (amfrt64.dll) is installed
// with the AMD graphics driver, so there is nothing to download. Frame generation only.
//
// FRC is a stream filter: it keeps the previous input and returns the frame halfway between it and the new one. So
// unlike NVIDIA VFG it can't produce an arbitrary timestep: one generated frame per real one (2x).
//
// FRC runs on a D3D11 device of its own on the renderer's adapter: D3D11 is FRC's tested engine, and on a private
// device its first initialization (which compiles FRC's shaders, about 10 s) can't hold up the video. Frames cross
// over in textures shared with D3D12:
//   D3D12 stream  copy prev / next into ring textures, Sync (FRC can read them as soon as they're submitted)
//   D3D11         FRC, copy its output into the output texture, Signal(fence)
//   D3D12 stream  Wait(fence), copy the output texture into out_ (the caller uploads it and syncs the stream)
#include "vfx_backend.h"
#include "common.h"
#include "gpu_d3d12.h"

#include <windows.h>
#include <d3d11_4.h>
#include <d3d12.h>
#include <dxgi1_4.h>

#include <cstdio>
#include <mutex>
#include <thread>

#include "amf/components/FRC.h"
#include "amf/core/Factory.h"

namespace {

template <typename T>
void SafeRelease(T*& p) {
  if (p) { p->Release(); p = nullptr; }
}

// ------------------------------------------------------------------ runtime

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

bool AmfInitLibrary(std::string* dirOut) {
  std::call_once(g_once, LoadAmf);
  if (dirOut) *dirOut = g_factory ? g_status : std::string();
  return g_factory != nullptr;
}

// "AMF runtime 1.5.3", or why it isn't available.
const std::string& AmfStatus() {
  std::call_once(g_once, LoadAmf);
  return g_status;
}

// ------------------------------------------------------------------ D3D11 side

// A D3D11 device on the D3D12 device's adapter, multithread-protected as AMF requires.
bool CreateD3D11(ID3D12Device* d12, ID3D11Device** dev, ID3D11DeviceContext** ctx, std::string* err) {
  IDXGIFactory4* factory = nullptr;
  if (FAILED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)))) {
    if (err) *err = "CreateDXGIFactory2 failed";
    return false;
  }
  IDXGIAdapter* adapter = nullptr;
  HRESULT hr = factory->EnumAdapterByLuid(d12->GetAdapterLuid(), IID_PPV_ARGS(&adapter));
  factory->Release();
  if (FAILED(hr)) {
    if (err) *err = "The renderer's adapter was not found";
    return false;
  }
  const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
  hr = D3D11CreateDevice(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, levels, 2, D3D11_SDK_VERSION, dev, nullptr, ctx);
  adapter->Release();
  if (FAILED(hr)) {
    if (err) *err = "D3D11CreateDevice failed (" + std::to_string(long(hr)) + ")";
    return false;
  }
  ID3D11Multithread* mt = nullptr;
  if (SUCCEEDED((*ctx)->QueryInterface(IID_PPV_ARGS(&mt)))) {
    mt->SetMultithreadProtected(TRUE);
    mt->Release();
  }
  return true;
}

// An RGBA8 texture the D3D12 stream and the D3D11 device share. Simultaneous access: neither API transitions it, and
// the fences order the two.
bool CreateShared(ID3D12Device* d12, ID3D11Device1* d11, int w, int h, ID3D12Resource** tex12,
                  ID3D11Texture2D** tex11) {
  D3D12_HEAP_PROPERTIES hp = {};
  hp.Type = D3D12_HEAP_TYPE_DEFAULT;
  D3D12_RESOURCE_DESC td = {};
  td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  td.Width = UINT64(w);
  td.Height = UINT(h);
  td.DepthOrArraySize = 1;
  td.MipLevels = 1;
  td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  td.SampleDesc.Count = 1;
  td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS |
             D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS;
  if (FAILED(d12->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_SHARED, &td, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                          IID_PPV_ARGS(tex12))))
    return false;
  HANDLE h12 = nullptr;
  if (FAILED(d12->CreateSharedHandle(*tex12, nullptr, GENERIC_ALL, nullptr, &h12))) return false;
  HRESULT hr = d11->OpenSharedResource1(h12, IID_PPV_ARGS(tex11));
  CloseHandle(h12);
  return SUCCEEDED(hr);
}

// ------------------------------------------------------------------ AmdFrameGen

class AmdFrameGen : public FrameGenBackend {
 public:
  ~AmdFrameGen() override { Shutdown(); }
  // quality: 0 Performance, 1 Balanced, 2 Quality (FRC's motion search profile).
  bool Init(int width, int height, int quality, GpuStream stream, std::string* err) override;
  bool Ready() const override { return frc_ != nullptr && !broken_; }
  const GpuImage* Run(const GpuImage& prev, uint64_t prevId, const GpuImage& next, uint64_t nextId, float t,
                      bool shotChange) override;

 private:
  void Shutdown();
  bool Submit(int slot);
  amf::AMFSurface* Receive(double waitSec);  // the next output (caller releases), or nullptr
  void DropOutputs();

  GpuStream stream_ = nullptr;
  bool streamUsed_ = false;  // work was queued on stream_ (sync it before releasing what it uses)
  ID3D12Device* d12_ = nullptr;
  ID3D11Device* dev11_ = nullptr;
  ID3D11DeviceContext* ctx11_ = nullptr;
  ID3D11DeviceContext4* ctx4_ = nullptr;
  amf::AMFContext* context_ = nullptr;
  amf::AMFComponent* frc_ = nullptr;
  // FRC's inputs are copies of the pipeline's frames: FRC holds on to the previous input, and the pipeline reuses its
  // slots as soon as the renderer releases them. A Run uses up to three.
  static constexpr int kRing = 4;
  ID3D12Resource* ring12_[kRing] = {};
  ID3D11Texture2D* ring11_[kRing] = {};
  int ringNext_ = 0;
  ID3D12Resource* out12_ = nullptr;
  ID3D11Texture2D* out11_ = nullptr;
  ID3D12Fence* fence12_ = nullptr;  // signalled by D3D11 when out11_ holds a new frame
  ID3D11Fence* fence11_ = nullptr;
  UINT64 fenceValue_ = 0;
  GpuImage out_;
  uint64_t lastId_ = 0;  // the frame FRC saw last (0: none, or FRC was reset)
  long long pts_ = 0;    // input timestamps (100 ns), just increasing
  int width_ = 0, height_ = 0;
  int failures_ = 0;     // logged up to a few times
  int misses_ = 0;       // consecutive runs without output
  bool broken_ = false;  // FRC stopped producing frames: Ready() turns false and the app shows real frames
  bool primed_ = false;  // FRC has been given its first frame twice (see Run)
};

void AmdFrameGen::Shutdown() {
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
  if (streamUsed_) gpu::Sync(stream_);  // the stream's copies may still use the shared textures
  streamUsed_ = false;
  if (ctx11_) {
    ctx11_->ClearState();
    ctx11_->Flush();
  }
  for (int i = 0; i < kRing; ++i) {
    SafeRelease(ring11_[i]);
    SafeRelease(ring12_[i]);
  }
  SafeRelease(out11_);
  SafeRelease(out12_);
  SafeRelease(fence11_);
  SafeRelease(fence12_);
  SafeRelease(ctx4_);
  SafeRelease(ctx11_);
  SafeRelease(dev11_);
  SafeRelease(d12_);
  out_.Free();
  ringNext_ = 0;
  fenceValue_ = 0;
  lastId_ = 0;
  width_ = height_ = 0;
  misses_ = 0;
  broken_ = false;
  primed_ = false;
}

bool AmdFrameGen::Init(int width, int height, int quality, GpuStream stream, std::string* err) {
  Shutdown();
  auto fail = [&](const std::string& what, long code) {
    if (err) *err = what + " (error " + std::to_string(code) + ")";
    LogF("amd fg: %s failed (%ld)", what.c_str(), code);
    Shutdown();
    return false;
  };
  d12_ = gpu_d3d12::Device();
  if (!d12_) {
    if (err) *err = "AMD frame generation runs on the D3D12 path only";
    return false;
  }
  d12_->AddRef();
  if (!AmfInitLibrary(nullptr)) {
    if (err) *err = AmfStatus();
    Shutdown();
    return false;
  }
  stream_ = stream;
  double t0 = NowSec();

  if (!CreateD3D11(d12_, &dev11_, &ctx11_, err)) {
    Shutdown();
    return false;
  }
  ID3D11Device1* dev1 = nullptr;
  ID3D11Device5* dev5 = nullptr;
  HRESULT hr = dev11_->QueryInterface(IID_PPV_ARGS(&dev1));
  if (SUCCEEDED(hr)) hr = dev11_->QueryInterface(IID_PPV_ARGS(&dev5));
  if (SUCCEEDED(hr)) hr = ctx11_->QueryInterface(IID_PPV_ARGS(&ctx4_));
  if (FAILED(hr)) {
    SafeRelease(dev1);
    SafeRelease(dev5);
    return fail("D3D11.4 (Windows 10 1703 or later)", long(hr));
  }
  bool shared = true;
  for (int i = 0; i < kRing && shared; ++i) shared = CreateShared(d12_, dev1, width, height, &ring12_[i], &ring11_[i]);
  if (shared) shared = CreateShared(d12_, dev1, width, height, &out12_, &out11_);
  dev1->Release();
  HANDLE hf = nullptr;
  if (shared) shared = SUCCEEDED(d12_->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&fence12_)));
  if (shared) shared = SUCCEEDED(d12_->CreateSharedHandle(fence12_, nullptr, GENERIC_ALL, nullptr, &hf));
  if (shared) {
    shared = SUCCEEDED(dev5->OpenSharedFence(hf, IID_PPV_ARGS(&fence11_)));
    CloseHandle(hf);
  }
  dev5->Release();
  if (!shared) return fail("Share textures between D3D12 and D3D11", 0);
  if (!out_.Alloc(width, height)) {
    if (err) *err = "Out of GPU memory";
    Shutdown();
    return false;
  }

  AMF_RESULT r = g_factory->CreateContext(&context_);
  if (r != AMF_OK) return fail("Create AMF context", r);
  r = context_->InitDX11(dev11_, amf::AMF_DX11_0);
  if (r != AMF_OK) return fail("Initialize AMF on D3D11", r);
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
  struct {
    const wchar_t* name;
    amf::AMFVariant value;
  } opts[] = {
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
  failures_ = 0;
  LogF("amd fg: FRC %dx%d quality %d (profile %d, search %d) ready in %.0f ms, %s", width, height, quality,
       int(profile), int(search), (NowSec() - t0) * 1000, AmfStatus().c_str());
  return true;
}

// Gives FRC ring texture `slot` (already written) as its next input.
bool AmdFrameGen::Submit(int slot) {
  amf::AMFSurface* s = nullptr;
  AMF_RESULT r = context_->CreateSurfaceFromDX11Native(ring11_[slot], &s, nullptr);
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

// Polls for FRC's next output for up to waitSec.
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

const GpuImage* AmdFrameGen::Run(const GpuImage& prev, uint64_t prevId, const GpuImage& next, uint64_t nextId, float,
                                 bool) {
  if (!Ready() || !prev.Valid() || !next.Valid() || prev.width != width_ || prev.height != height_ ||
      next.width != width_ || next.height != height_)
    return nullptr;

  // FRC last saw some other frame (start, a dropped frame, a jump): restart its history at prev, so the output is
  // between prev and next rather than between that frame and prev.
  bool restart = lastId_ == 0 || lastId_ != prevId;
  // After Init, FRC's first output is a copy of the frame before rather than a midpoint (seen on a Radeon 8060S, AMF
  // 1.5.3, at every quality). Giving it the first frame twice fixes that, at no cost afterwards.
  bool prime = restart && !primed_;

  // The inputs, into ring textures on the stream. FRC may read them as soon as they're submitted, so wait for them.
  int slots[3];
  int n = 0;
  bool copied = true;
  auto copy = [&](const GpuImage& img) {
    int k = ringNext_;
    ringNext_ = (ringNext_ + 1) % kRing;
    slots[n++] = k;
    copied = gpu_d3d12::CopyImageToTexture(img, ring12_[k], stream_) && copied;
  };
  if (restart) copy(prev);
  if (prime) copy(prev);
  copy(next);
  streamUsed_ = true;
  if (!gpu::Sync(stream_) || !copied) return nullptr;

  DropOutputs();  // anything still queued belongs to an earlier pair
  int i = 0;
  if (restart) {
    frc_->Flush();
    lastId_ = 0;
    if (!Submit(slots[i++])) return nullptr;
    DropOutputs();
    if (prime) {
      if (!Submit(slots[i++])) return nullptr;
      DropOutputs();
      primed_ = true;
    }
  }
  lastId_ = 0;
  if (!Submit(slots[i])) return nullptr;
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
      ctx11_->CopySubresourceRegion(out11_, 0, 0, 0, 0, tex, D3D11CalcSubresource(0, UINT(index), d.MipLevels), &box);
      ok = true;
    } else if (failures_++ < 5) {
      LogF("amd fg: unexpected FRC output format %d", int(d.Format));
    }
  }
  s->Release();
  if (!ok) return nullptr;
  if (FAILED(ctx4_->Signal(fence11_, ++fenceValue_))) return nullptr;
  ctx11_->Flush();

  // Back on the stream, once D3D11 has written the output texture.
  if (!gpu_d3d12::Wait(stream_, fence12_, fenceValue_) || !gpu_d3d12::CopyTextureToImage(out12_, out_, stream_))
    return nullptr;
  return &out_;
}

}  // namespace

const VfxBackend kAmdVfx = {
    "AMD FRC",
    AmfInitLibrary,
    AmfStatus,
    2,  // the midpoint only
    []() -> std::unique_ptr<FrameGenBackend> { return std::make_unique<AmdFrameGen>(); },
    nullptr,  // no super resolution
};
