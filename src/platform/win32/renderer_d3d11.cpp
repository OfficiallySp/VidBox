// renderer.h on Direct3D 11 (Windows): flip-model swap chain on the host's HWND, CUDA-D3D11 interop.
#include "renderer.h"
#include "common.h"
#include "host.h"

#include <windows.h>
#include <d3d11.h>
#include <dxgi1_6.h>
#include <d3dcompiler.h>
#include <cuda_d3d11_interop.h>
#include <cuda_runtime.h>

#include <algorithm>
#include <cmath>
#include <cstring>

template <typename T>
static void SafeRelease(T*& p) {
  if (p) { p->Release(); p = nullptr; }
}

struct Renderer::Impl {
  HWND hwnd = nullptr;
  IDXGIFactory6* factory = nullptr;
  ID3D11Device* device = nullptr;
  ID3D11DeviceContext* context = nullptr;
  IDXGISwapChain2* swap = nullptr;
  HANDLE frameWait = nullptr;
  ID3D11RenderTargetView* rtv = nullptr;

  ID3D11Texture2D* videoTex = nullptr;
  ID3D11ShaderResourceView* videoSrv = nullptr;
  cudaGraphicsResource* videoRes = nullptr;

  // DrawVideo's pipeline (created on first use)
  ID3D11VertexShader* blitVs = nullptr;
  ID3D11PixelShader* blitPs = nullptr;
  ID3D11Buffer* blitCb = nullptr;  // scaler parameters
  bool blitFailed = false;

  void CreateRenderTarget() {
    ID3D11Texture2D* back = nullptr;
    swap->GetBuffer(0, IID_PPV_ARGS(&back));
    if (back) {
      device->CreateRenderTargetView(back, nullptr, &rtv);
      back->Release();
    }
  }
  bool EnsureBlit();
};

Renderer::Renderer() : impl_(std::make_unique<Impl>()) {}
Renderer::~Renderer() { Shutdown(); }

bool Renderer::Init(VideoHost* host, std::string* err) {
  Impl& m = *impl_;
  m.hwnd = static_cast<HWND>(host->NativeView());
  if (FAILED(CreateDXGIFactory2(0, IID_PPV_ARGS(&m.factory)))) { if (err) *err = "CreateDXGIFactory2 failed"; return false; }

  // Pick the NVIDIA GPU explicitly (the monitor may be attached to another card).
  IDXGIAdapter1* chosen = nullptr;
  for (UINT i = 0;; ++i) {
    IDXGIAdapter1* a = nullptr;
    if (m.factory->EnumAdapterByGpuPreference(i, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&a)) != S_OK) break;
    DXGI_ADAPTER_DESC1 d;
    a->GetDesc1(&d);
    LogF("adapter %u: %s (vendor %04x)", i, Narrow(d.Description).c_str(), d.VendorId);
    if (!chosen && d.VendorId == 0x10DE && !(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) { chosen = a; continue; }
    a->Release();
  }
  if (!chosen) {
    if (err) *err = "No NVIDIA GPU found. VidBox needs an RTX 40 or 50 series card for frame generation.";
    return false;
  }
  DXGI_ADAPTER_DESC1 desc;
  chosen->GetDesc1(&desc);
  adapterName_ = Narrow(desc.Description);

  D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
  UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
  HRESULT hr = D3D11CreateDevice(chosen, D3D_DRIVER_TYPE_UNKNOWN, nullptr, flags, levels, 2, D3D11_SDK_VERSION,
                                 &m.device, nullptr, &m.context);
  if (FAILED(hr)) { chosen->Release(); if (err) *err = "D3D11CreateDevice failed"; return false; }

  if (cudaD3D11GetDevice(&gpuDevice_, chosen) != cudaSuccess) {
    chosen->Release();
    if (err) *err = "CUDA is not available on " + adapterName_ + " (driver too old?)";
    return false;
  }
  chosen->Release();
  cudaSetDevice(gpuDevice_);
  // FFmpeg's NVDEC shares this primary context and requires blocking-sync scheduling flags.
  cudaSetDeviceFlags(cudaDeviceScheduleBlockingSync);
  cudaFree(nullptr);  // create the primary context now

  BOOL allowTearing = FALSE;
  m.factory->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &allowTearing, sizeof(allowTearing));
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
  hr = m.factory->CreateSwapChainForHwnd(m.device, m.hwnd, &sd, nullptr, nullptr, &sc1);
  if (FAILED(hr)) { if (err) *err = "CreateSwapChainForHwnd failed"; return false; }
  sc1->QueryInterface(IID_PPV_ARGS(&m.swap));
  sc1->Release();
  m.factory->MakeWindowAssociation(m.hwnd, DXGI_MWA_NO_ALT_ENTER);
  m.swap->SetMaximumFrameLatency(1);
  m.frameWait = m.swap->GetFrameLatencyWaitableObject();
  m.CreateRenderTarget();
  LogF("renderer: %s, CUDA device %d, tearing %d", adapterName_.c_str(), gpuDevice_, int(tearing_));
  return true;
}

void Renderer::Shutdown() {
  Impl& m = *impl_;
  SafeRelease(m.blitCb);
  SafeRelease(m.blitPs);
  SafeRelease(m.blitVs);
  if (m.videoRes) { cudaGraphicsUnregisterResource(m.videoRes); m.videoRes = nullptr; }
  SafeRelease(m.videoSrv);
  SafeRelease(m.videoTex);
  SafeRelease(m.rtv);
  if (m.frameWait) { CloseHandle(m.frameWait); m.frameWait = nullptr; }
  SafeRelease(m.swap);
  SafeRelease(m.context);
  SafeRelease(m.device);
  SafeRelease(m.factory);
  hasVideo_ = false;
}

void Renderer::Resize(int w, int h) {
  Impl& m = *impl_;
  if (!m.swap || w <= 0 || h <= 0) return;
  SafeRelease(m.rtv);
  m.context->ClearState();
  m.context->Flush();
  m.swap->ResizeBuffers(0, UINT(w), UINT(h), DXGI_FORMAT_UNKNOWN,
                        DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT |
                            (tearing_ ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0));
  m.CreateRenderTarget();
}

void* Renderer::FrameWaitHandle() const { return impl_->frameWait; }

void Renderer::BeginFrame(float r, float g, float b) {
  Impl& m = *impl_;
  const float c[4] = {r, g, b, 1.0f};
  m.context->OMSetRenderTargets(1, &m.rtv, nullptr);
  m.context->ClearRenderTargetView(m.rtv, c);
}

Renderer::PresentResult Renderer::Present(bool vsync) {
  UINT flags = 0;
  if (!vsync && tearing_) flags |= DXGI_PRESENT_ALLOW_TEARING;
  HRESULT hr = impl_->swap->Present(vsync ? 1 : 0, flags);
  if (hr == DXGI_STATUS_OCCLUDED) return PresentResult::Occluded;
  return FAILED(hr) ? PresentResult::Error : PresentResult::Ok;
}

bool Renderer::UploadVideo(const GpuImage& img, GpuStream stream) {
  Impl& m = *impl_;
  if (!img.Valid()) return false;
  if (!m.videoTex || videoW_ != img.width || videoH_ != img.height) {
    if (m.videoRes) { cudaGraphicsUnregisterResource(m.videoRes); m.videoRes = nullptr; }
    SafeRelease(m.videoSrv);
    SafeRelease(m.videoTex);
    videoW_ = videoH_ = 0;
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = UINT(img.width);
    td.Height = UINT(img.height);
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(m.device->CreateTexture2D(&td, nullptr, &m.videoTex))) return false;
    m.device->CreateShaderResourceView(m.videoTex, nullptr, &m.videoSrv);
    if (cudaGraphicsD3D11RegisterResource(&m.videoRes, m.videoTex, cudaGraphicsRegisterFlagsNone) != cudaSuccess) {
      LogF("renderer: cudaGraphicsD3D11RegisterResource failed");
      return false;
    }
    cudaGraphicsResourceSetMapFlags(m.videoRes, cudaGraphicsMapFlagsWriteDiscard);
    videoW_ = img.width;
    videoH_ = img.height;
  }
  if (cudaGraphicsMapResources(1, &m.videoRes, stream) != cudaSuccess) return false;
  cudaArray_t arr = nullptr;
  cudaGraphicsSubResourceGetMappedArray(&arr, m.videoRes, 0, 0);
  cudaError_t e = cudaMemcpy2DToArrayAsync(arr, 0, 0, img.ptr, img.pitch, size_t(img.width) * 4, size_t(img.height),
                                           cudaMemcpyDeviceToDevice, stream);
  cudaGraphicsUnmapResources(1, &m.videoRes, stream);
  if (e == cudaSuccess) hasVideo_ = true;
  return e == cudaSuccess;
}

double Renderer::RefreshRate() {
  double now = NowSec();
  if (now - refreshQueried_ > 2.0) {
    refreshQueried_ = now;
    HMONITOR mon = MonitorFromWindow(impl_->hwnd, MONITOR_DEFAULTTONEAREST);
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
// when enlarging it stays sharper than bilinear. (Same filter in renderer_gl.cpp and renderer_metal.mm.)
static const char kBlitHlsl[] = R"(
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
)";

bool Renderer::Impl::EnsureBlit() {
  if (blitVs && blitPs && blitCb) return true;
  if (blitFailed) return false;
  blitFailed = true;  // cleared on success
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
  if (ok) ok = SUCCEEDED(device->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, &blitVs)) &&
               SUCCEEDED(device->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), nullptr, &blitPs));
  SafeRelease(vsb);
  SafeRelease(psb);
  if (ok) {
    D3D11_BUFFER_DESC bd = {};
    bd.ByteWidth = 16;
    bd.Usage = D3D11_USAGE_DYNAMIC;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    ok = SUCCEEDED(device->CreateBuffer(&bd, nullptr, &blitCb));
  }
  if (!ok) return false;
  blitFailed = false;
  return true;
}

void Renderer::DrawVideo(float x0, float y0, float x1, float y1) {
  Impl& m = *impl_;
  // Whole pixels, so a 1:1 video lands exactly on the screen's pixels instead of half a pixel off (blurred).
  x0 = std::round(x0); y0 = std::round(y0); x1 = std::round(x1); y1 = std::round(y1);
  if (!hasVideo_ || !m.videoSrv || x1 <= x0 || y1 <= y0 || videoW_ <= 0 || videoH_ <= 0 || !m.EnsureBlit()) return;
  D3D11_MAPPED_SUBRESOURCE mp;
  if (FAILED(m.context->Map(m.blitCb, 0, D3D11_MAP_WRITE_DISCARD, 0, &mp))) return;
  // Shrinking by more than 8x would need a huge filter; past that it just skips pixels.
  float cb[4] = {float(videoW_), float(videoH_), std::clamp((x1 - x0) / videoW_, 0.125f, 1.0f),
                 std::clamp((y1 - y0) / videoH_, 0.125f, 1.0f)};
  memcpy(mp.pData, cb, sizeof(cb));
  m.context->Unmap(m.blitCb, 0);
  D3D11_VIEWPORT vp = {x0, y0, x1 - x0, y1 - y0, 0.0f, 1.0f};
  m.context->RSSetViewports(1, &vp);
  m.context->RSSetState(nullptr);
  m.context->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
  m.context->OMSetDepthStencilState(nullptr, 0);
  m.context->IASetInputLayout(nullptr);
  m.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  m.context->VSSetShader(m.blitVs, nullptr, 0);
  m.context->PSSetShader(m.blitPs, nullptr, 0);
  m.context->PSSetShaderResources(0, 1, &m.videoSrv);
  m.context->PSSetConstantBuffers(0, 1, &m.blitCb);
  m.context->Draw(3, 0);
  ID3D11ShaderResourceView* none = nullptr;
  m.context->PSSetShaderResources(0, 1, &none);  // the texture is written by CUDA next frame
}
