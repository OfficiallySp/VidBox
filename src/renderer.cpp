#include "renderer.h"
#include "common.h"

#include "settings.h"

#include <d3d10.h>  // ID3D10Multithread
#include <d3dcompiler.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <cuda_d3d11_interop.h>
#include <cuda_runtime.h>

template <typename T>
static void SafeRelease(T*& p) {
  if (p) { p->Release(); p = nullptr; }
}

// Creates the device on `adapter` for one backend. CUDA: the NVIDIA path (fails if CUDA can't use the adapter).
// D3D11: also enables video decoding (D3D11VA) and multithread protection (several threads share the context).
bool Renderer::CreateDevice(IDXGIAdapter1* adapter, bool cuda, std::string* why) {
  DXGI_ADAPTER_DESC1 desc;
  adapter->GetDesc1(&desc);
  std::string name = Narrow(desc.Description);
  D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
  UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
  if (!cuda) flags |= D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
  HRESULT hr = D3D11CreateDevice(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, flags, levels, 2, D3D11_SDK_VERSION,
                                 &device_, nullptr, &context_);
  if (FAILED(hr) && (flags & D3D11_CREATE_DEVICE_VIDEO_SUPPORT)) {
    LogF("renderer: no D3D11 video support on %s; decoding in software", name.c_str());
    flags &= ~UINT(D3D11_CREATE_DEVICE_VIDEO_SUPPORT);
    hr = D3D11CreateDevice(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, flags, levels, 2, D3D11_SDK_VERSION, &device_,
                           nullptr, &context_);
  }
  if (FAILED(hr)) {
    *why = "D3D11CreateDevice failed on " + name;
    return false;
  }
  if (cuda) {
    if (cudaD3D11GetDevice(&cudaDevice_, adapter) != cudaSuccess) {
      *why = "CUDA is not available on " + name + " (driver too old?)";
      SafeRelease(context_);
      SafeRelease(device_);
      return false;
    }
    cudaSetDevice(cudaDevice_);
    // FFmpeg's NVDEC shares this primary context and requires blocking-sync scheduling flags.
    cudaSetDeviceFlags(cudaDeviceScheduleBlockingSync);
    cudaFree(nullptr);  // create the primary context now
    SetCudaBackend();
  } else {
    // Every user of the immediate context holds GpuLock; this also covers any access from AMF's own threads.
    ID3D10Multithread* mt = nullptr;
    if (SUCCEEDED(device_->QueryInterface(__uuidof(ID3D10Multithread), reinterpret_cast<void**>(&mt)))) {
      mt->SetMultithreadProtected(TRUE);
      mt->Release();
    }
    cudaDevice_ = -1;
    SetD3D11Backend(device_, context_);
  }
  adapterName_ = desc.Description;
  vendorId_ = desc.VendorId;
  return true;
}

bool Renderer::Init(HWND hwnd, std::string* err) {
  hwnd_ = hwnd;
  ClearBackend();
  if (FAILED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory_)))) { if (err) *err = "CreateDXGIFactory2 failed"; return false; }

  // Pick the GPU explicitly (the monitor may be attached to another card): an NVIDIA GPU for the CUDA path, else an
  // AMD GPU (frame generation with AMF), else any other hardware GPU for the D3D11 path.
  IDXGIAdapter1 *nvidia = nullptr, *amd = nullptr, *other = nullptr;
  for (UINT i = 0;; ++i) {
    IDXGIAdapter1* a = nullptr;
    if (factory_->EnumAdapterByGpuPreference(i, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&a)) != S_OK) break;
    DXGI_ADAPTER_DESC1 d;
    a->GetDesc1(&d);
    LogF("adapter %u: %s (vendor %04x)", i, Narrow(d.Description).c_str(), d.VendorId);
    IDXGIAdapter1** slot = (d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) ? nullptr
                           : d.VendorId == 0x10DE                ? &nvidia
                           : d.VendorId == 0x1002                ? &amd
                                                                 : &other;
    if (slot && !*slot) *slot = a;
    else a->Release();
  }

  GpuBackendPref pref = GetSettings().gpuBackend;
  std::string why;
  bool ok = false;
  if (nvidia && pref != GpuBackendPref::D3D11) ok = CreateDevice(nvidia, true, &why);
  if (!ok && pref != GpuBackendPref::Cuda) {
    if (!why.empty()) LogF("renderer: %s; using the D3D11 path", why.c_str());
    for (IDXGIAdapter1* a : {amd, other, nvidia})
      if (a && !ok) ok = CreateDevice(a, false, &why);
  }
  for (IDXGIAdapter1* a : {nvidia, amd, other})
    if (a) a->Release();
  if (!ok) {
    if (err) {
      if (pref == GpuBackendPref::Cuda)
        *err = nvidia ? why : "No NVIDIA GPU found. Set the GPU path to Automatic to use another GPU.";
      else
        *err = why.empty() ? "No GPU with Direct3D 11 found." : why;
    }
    return false;
  }

  BOOL allowTearing = FALSE;
  factory_->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &allowTearing, sizeof(allowTearing));
  tearing_ = allowTearing != FALSE;

  DXGI_SWAP_CHAIN_DESC1 sd = {};
  sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  sd.SampleDesc.Count = 1;
  sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
  sd.BufferCount = 3;
  sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
  sd.Scaling = DXGI_SCALING_NONE;
  sd.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
  sd.Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT | (tearing_ ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0);
  IDXGISwapChain1* sc1 = nullptr;
  HRESULT hr = factory_->CreateSwapChainForHwnd(device_, hwnd, &sd, nullptr, nullptr, &sc1);
  if (FAILED(hr)) { if (err) *err = "CreateSwapChainForHwnd failed"; return false; }
  sc1->QueryInterface(IID_PPV_ARGS(&swap_));
  sc1->Release();
  factory_->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER);
  swap_->SetMaximumFrameLatency(1);
  frameWait_ = swap_->GetFrameLatencyWaitableObject();
  CreateRenderTarget();
  LogF("renderer: %s, %s backend, CUDA device %d, tearing %d", Narrow(adapterName_).c_str(),
       BackendName(ActiveBackend()), cudaDevice_, int(tearing_));
  return true;
}

void Renderer::Shutdown() {
  SafeRelease(blitCb_);
  SafeRelease(blitPs_);
  SafeRelease(blitVs_);
  if (videoRes_) { cudaGraphicsUnregisterResource(videoRes_); videoRes_ = nullptr; }
  SafeRelease(videoSrv_);
  SafeRelease(videoTex_);
  CleanupRenderTarget();
  if (frameWait_) { CloseHandle(frameWait_); frameWait_ = nullptr; }
  SafeRelease(swap_);
  SafeRelease(context_);
  SafeRelease(device_);
  SafeRelease(factory_);
  ClearBackend();
}

void Renderer::CreateRenderTarget() {
  ID3D11Texture2D* back = nullptr;
  swap_->GetBuffer(0, IID_PPV_ARGS(&back));
  if (back) {
    device_->CreateRenderTargetView(back, nullptr, &rtv_);
    back->Release();
  }
}

void Renderer::CleanupRenderTarget() { SafeRelease(rtv_); }

void Renderer::Resize(int w, int h) {
  if (!swap_ || w <= 0 || h <= 0) return;
  GpuLock lock;
  CleanupRenderTarget();
  context_->ClearState();
  context_->Flush();
  swap_->ResizeBuffers(0, UINT(w), UINT(h), DXGI_FORMAT_UNKNOWN,
                       DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT |
                           (tearing_ ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0));
  CreateRenderTarget();
}

void Renderer::WaitForNextFrame() {
  if (frameWait_) WaitForSingleObjectEx(frameWait_, 100, TRUE);
}

void Renderer::BeginFrame(float r, float g, float b) {
  GpuLock lock;
  const float c[4] = {r, g, b, 1.0f};
  context_->OMSetRenderTargets(1, &rtv_, nullptr);
  context_->ClearRenderTargetView(rtv_, c);
}

HRESULT Renderer::Present(bool vsync) {
  UINT flags = 0;
  if (!vsync && tearing_) flags |= DXGI_PRESENT_ALLOW_TEARING;
  GpuLock lock;
  return swap_->Present(vsync ? 1 : 0, flags);
}

bool Renderer::EnsureVideoTexture(int w, int h) {
  if (videoTex_ && videoW_ == w && videoH_ == h) return true;
  if (videoRes_) { cudaGraphicsUnregisterResource(videoRes_); videoRes_ = nullptr; }
  SafeRelease(videoSrv_);
  SafeRelease(videoTex_);
  D3D11_TEXTURE2D_DESC td = {};
  td.Width = UINT(w);
  td.Height = UINT(h);
  td.MipLevels = 1;
  td.ArraySize = 1;
  td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  td.SampleDesc.Count = 1;
  td.Usage = D3D11_USAGE_DEFAULT;
  td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
  if (FAILED(device_->CreateTexture2D(&td, nullptr, &videoTex_))) return false;
  device_->CreateShaderResourceView(videoTex_, nullptr, &videoSrv_);
  if (UsingD3D11()) {  // filled with CopyResource, no CUDA interop
    videoW_ = w;
    videoH_ = h;
    return true;
  }
  if (cudaGraphicsD3D11RegisterResource(&videoRes_, videoTex_, cudaGraphicsRegisterFlagsNone) != cudaSuccess) {
    LogF("renderer: cudaGraphicsD3D11RegisterResource failed");
    return false;
  }
  cudaGraphicsResourceSetMapFlags(videoRes_, cudaGraphicsMapFlagsWriteDiscard);
  videoW_ = w;
  videoH_ = h;
  return true;
}

bool Renderer::UploadVideo(const GpuImage& img, cudaStream_t stream) {
  if (!img.Valid() || !EnsureVideoTexture(img.width, img.height)) return false;
  if (UsingD3D11()) {
    if (!img.tex) return false;
    GpuLock lock;
    context_->CopyResource(videoTex_, img.tex);
    hasVideo_ = true;
    return true;
  }
  if (cudaGraphicsMapResources(1, &videoRes_, stream) != cudaSuccess) return false;
  cudaArray_t arr = nullptr;
  cudaGraphicsSubResourceGetMappedArray(&arr, videoRes_, 0, 0);
  cudaError_t e = cudaMemcpy2DToArrayAsync(arr, 0, 0, img.ptr, img.pitch, size_t(img.width) * 4, size_t(img.height),
                                           cudaMemcpyDeviceToDevice, stream);
  cudaGraphicsUnmapResources(1, &videoRes_, stream);
  if (e == cudaSuccess) hasVideo_ = true;
  return e == cudaSuccess;
}

double Renderer::RefreshRate() {
  double now = NowSec();
  if (now - refreshQueried_ > 2.0) {
    refreshQueried_ = now;
    HMONITOR mon = MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST);
    MONITORINFOEXW mi = {};
    mi.cbSize = sizeof(mi);
    if (GetMonitorInfoW(mon, &mi)) {
      DEVMODEW dm = {};
      dm.dmSize = sizeof(dm);
      if (EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm) && dm.dmDisplayFrequency > 1)
        refreshHz_ = dm.dmDisplayFrequency == 59 ? 59.94 : double(dm.dmDisplayFrequency);
    }
  }
  return refreshHz_;
}

// One triangle covering the viewport; the viewport is the video rectangle.
// Scaling is a Catmull-Rom (bicubic) filter. When shrinking, the filter is widened by the shrink factor so every
// source pixel contributes (plain bilinear skips pixels and makes text jagged); at 1:1 it returns the exact pixels;
// when enlarging it stays sharper than bilinear.
static const char kBlitHlsl[] = R"HLSL(
struct V { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
V vs(uint id : SV_VertexID) {
  V o;
  o.uv = float2((id << 1) & 2, id & 2);
  o.pos = float4(o.uv * float2(2, -2) + float2(-1, 1), 0, 1);
  return o;
}
Texture2D tex : register(t0);
cbuffer Scale : register(b0) {
  float2 srcSize;  // video texture size
  float2 k;        // min(1, output / source) per axis: the filter's width is 2 / k source pixels each side
};
float CatmullRom(float x) {
  x = abs(x);
  if (x < 1) return (1.5 * x - 2.5) * x * x + 1;
  if (x < 2) return ((-0.5 * x + 2.5) * x - 4) * x + 2;
  return 0;
}
float4 ps(V i) : SV_Target {
  float2 p = i.uv * srcSize - 0.5;  // position in source pixels (pixel centres on integers)
  float2 r = 2 / k;
  int2 lo = int2(floor(p - r)) + 1, hi = int2(ceil(p + r)) - 1;
  int2 last = int2(srcSize) - 1;
  float3 acc = 0;
  float wsum = 0;
  [loop] for (int y = lo.y; y <= hi.y; ++y) {
    float wy = CatmullRom((y - p.y) * k.y);
    if (wy == 0) continue;
    int sy = clamp(y, 0, last.y);
    [loop] for (int x = lo.x; x <= hi.x; ++x) {
      float w = CatmullRom((x - p.x) * k.x) * wy;
      acc += tex.Load(int3(clamp(x, 0, last.x), sy, 0)).rgb * w;
      wsum += w;
    }
  }
  return float4(saturate(acc / wsum), 1);
}
)HLSL";
// shader-check: vert vs frag ps

bool Renderer::EnsureBlit() {
  if (blitVs_ && blitPs_ && blitCb_) return true;
  if (blitFailed_) return false;
  blitFailed_ = true;  // cleared on success
  ID3DBlob *vsb = nullptr, *psb = nullptr, *errb = nullptr;
  auto compile = [&](const char* entry, const char* target, ID3DBlob** out) {
    HRESULT hr = D3DCompile(kBlitHlsl, sizeof(kBlitHlsl) - 1, "blit", nullptr, nullptr, entry, target,
                            D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, out, &errb);
    if (FAILED(hr)) {
      LogF("renderer: blit %s compile failed: %s", entry, errb ? (const char*)errb->GetBufferPointer() : "?");
      SafeRelease(errb);
      return false;
    }
    return true;
  };
  bool ok = compile("vs", "vs_5_0", &vsb) && compile("ps", "ps_5_0", &psb);
  if (ok) ok = SUCCEEDED(device_->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, &blitVs_)) &&
               SUCCEEDED(device_->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), nullptr, &blitPs_));
  SafeRelease(vsb);
  SafeRelease(psb);
  if (ok) {
    D3D11_BUFFER_DESC bd = {};
    bd.ByteWidth = 16;
    bd.Usage = D3D11_USAGE_DYNAMIC;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    ok = SUCCEEDED(device_->CreateBuffer(&bd, nullptr, &blitCb_));
  }
  if (!ok) return false;
  blitFailed_ = false;
  return true;
}

void Renderer::DrawVideo(float x0, float y0, float x1, float y1) {
  // Whole pixels, so a 1:1 video lands exactly on the screen's pixels instead of half a pixel off (blurred).
  x0 = std::round(x0); y0 = std::round(y0); x1 = std::round(x1); y1 = std::round(y1);
  if (!hasVideo_ || !videoSrv_ || x1 <= x0 || y1 <= y0 || videoW_ <= 0 || videoH_ <= 0 || !EnsureBlit()) return;
  GpuLock lock;
  D3D11_MAPPED_SUBRESOURCE m;
  if (FAILED(context_->Map(blitCb_, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) return;
  // Shrinking by more than 8x would need a huge filter; past that it just skips pixels.
  float cb[4] = {float(videoW_), float(videoH_), std::clamp((x1 - x0) / videoW_, 0.125f, 1.0f),
                 std::clamp((y1 - y0) / videoH_, 0.125f, 1.0f)};
  memcpy(m.pData, cb, sizeof(cb));
  context_->Unmap(blitCb_, 0);
  D3D11_VIEWPORT vp = {x0, y0, x1 - x0, y1 - y0, 0.0f, 1.0f};
  context_->RSSetViewports(1, &vp);
  context_->RSSetState(nullptr);
  context_->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
  context_->OMSetDepthStencilState(nullptr, 0);
  context_->IASetInputLayout(nullptr);
  context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  context_->VSSetShader(blitVs_, nullptr, 0);
  context_->PSSetShader(blitPs_, nullptr, 0);
  context_->PSSetShaderResources(0, 1, &videoSrv_);
  context_->PSSetConstantBuffers(0, 1, &blitCb_);
  context_->Draw(3, 0);
  ID3D11ShaderResourceView* none = nullptr;
  context_->PSSetShaderResources(0, 1, &none);  // the texture is written (CUDA or CopyResource) next frame
}
