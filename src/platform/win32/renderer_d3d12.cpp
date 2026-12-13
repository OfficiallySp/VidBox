// renderer.h on Direct3D 12 (Windows): flip-model swap chain on the host's HWND.
//
// The pipeline runs on one of two GPU paths (gpu.h), picked here at startup from the adapters and Settings::gpuPath:
//   CUDA   NVIDIA. The video texture is a shared D3D12 resource imported into CUDA as external memory, and the
//          fences below are imported into CUDA as external semaphores.
//   D3D12  any other GPU (AMD, Intel). The pipeline runs on this device's compute queues (gpu_d3d12.cpp), which
//          copy into the video texture themselves.
// Two fences order the pipeline's uploads and the frames without CPU waits:
//   frameFence   signalled by the queue after each frame; the upload waits for it before overwriting the texture
//   uploadFence  signalled after each upload; the queue waits for it before drawing
// The device is also used by the DLSS Neural Rendering stage (nr.h, CUDA path), which runs on its own queue, and by
// AMD frame generation (D3D12 path).
#include "renderer.h"
#include "common.h"
#include "gpu_d3d12.h"
#include "host.h"
#include "settings.h"

#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <d3dcompiler.h>
#include <cuda_runtime.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

template <typename T>
static void SafeRelease(T*& p) {
  if (p) { p->Release(); p = nullptr; }
}

static constexpr UINT kBuffers = 3;

struct Renderer::Impl {
  HWND hwnd = nullptr;
  IDXGIFactory6* factory = nullptr;
  ID3D12Device* device = nullptr;
  bool cuda = false;  // the pipeline's GPU path: CUDA interop, else D3D12 compute (gpu_d3d12)
  ID3D12CommandQueue* queue = nullptr;
  IDXGISwapChain3* swap = nullptr;
  HANDLE frameWait = nullptr;
  UINT swapFlags = 0;

  ID3D12DescriptorHeap* rtvHeap = nullptr;
  UINT rtvStride = 0;
  ID3D12Resource* back[kBuffers] = {};
  ID3D12CommandAllocator* alloc[kBuffers] = {};
  UINT64 allocDone[kBuffers] = {};  // frameFence value that frees each allocator
  ID3D12GraphicsCommandList* list = nullptr;
  bool recording = false;
  UINT backIndex = 0;

  ID3D12Fence* frameFence = nullptr;
  UINT64 frameValue = 0;
  HANDLE fenceEvent = nullptr;
  cudaExternalSemaphore_t frameSem = nullptr;

  ID3D12Fence* uploadFence = nullptr;
  UINT64 uploadValue = 0;
  UINT64 uploadWaited = 0;  // last value the queue was told to wait for
  cudaExternalSemaphore_t uploadSem = nullptr;

  // video texture (shared with CUDA on the CUDA path)
  ID3D12Resource* videoTex = nullptr;
  ID3D12DescriptorHeap* srvHeap = nullptr;
  cudaExternalMemory_t videoMem = nullptr;
  cudaMipmappedArray_t videoMip = nullptr;
  cudaArray_t videoArr = nullptr;

  // DrawVideo's pipeline (created on first use)
  ID3D12RootSignature* rootSig = nullptr;
  ID3D12PipelineState* pso = nullptr;
  bool blitFailed = false;

  bool EnsureBlit();
  void CreateRenderTargets();
  void ReleaseRenderTargets() { for (auto& b : back) SafeRelease(b); }
  void WaitIdle();
  void ReleaseVideo();
};

// Imports a shared D3D12 fence into CUDA.
static cudaExternalSemaphore_t ImportFence(ID3D12Device* dev, ID3D12Fence* fence) {
  HANDLE h = nullptr;
  if (FAILED(dev->CreateSharedHandle(fence, nullptr, GENERIC_ALL, nullptr, &h))) return nullptr;
  cudaExternalSemaphoreHandleDesc d = {};
  d.type = cudaExternalSemaphoreHandleTypeD3D12Fence;
  d.handle.win32.handle = h;
  cudaExternalSemaphore_t sem = nullptr;
  cudaError_t e = cudaImportExternalSemaphore(&sem, &d);
  CloseHandle(h);
  return e == cudaSuccess ? sem : nullptr;
}

void Renderer::Impl::CreateRenderTargets() {
  D3D12_CPU_DESCRIPTOR_HANDLE h = rtvHeap->GetCPUDescriptorHandleForHeapStart();
  for (UINT i = 0; i < kBuffers; ++i) {
    if (SUCCEEDED(swap->GetBuffer(i, IID_PPV_ARGS(&back[i])))) device->CreateRenderTargetView(back[i], nullptr, h);
    h.ptr += rtvStride;
  }
}

void Renderer::Impl::WaitIdle() {
  if (!queue || !frameFence) return;
  queue->Signal(frameFence, ++frameValue);
  if (frameFence->GetCompletedValue() < frameValue) {
    frameFence->SetEventOnCompletion(frameValue, fenceEvent);
    WaitForSingleObject(fenceEvent, 5000);
  }
}

void Renderer::Impl::ReleaseVideo() {
  if (videoMip) { cudaFreeMipmappedArray(videoMip); videoMip = nullptr; }
  videoArr = nullptr;
  if (videoMem) { cudaDestroyExternalMemory(videoMem); videoMem = nullptr; }
  SafeRelease(videoTex);
}

// CUDA path: imports the video texture into CUDA as a mapped array.
static bool ImportVideo(Renderer::Impl& m, const D3D12_RESOURCE_DESC& td) {
  HANDLE h = nullptr;
  if (FAILED(m.device->CreateSharedHandle(m.videoTex, nullptr, GENERIC_ALL, nullptr, &h))) {
    LogF("renderer: CreateSharedHandle failed for the video texture");
    m.ReleaseVideo();
    return false;
  }
  D3D12_RESOURCE_ALLOCATION_INFO ai = m.device->GetResourceAllocationInfo(0, 1, &td);
  cudaExternalMemoryHandleDesc md = {};
  md.type = cudaExternalMemoryHandleTypeD3D12Resource;
  md.handle.win32.handle = h;
  md.size = ai.SizeInBytes;
  md.flags = cudaExternalMemoryDedicated;
  cudaError_t e = cudaImportExternalMemory(&m.videoMem, &md);
  CloseHandle(h);
  if (e == cudaSuccess) {
    cudaExternalMemoryMipmappedArrayDesc ad = {};
    ad.formatDesc = cudaCreateChannelDesc(8, 8, 8, 8, cudaChannelFormatKindUnsigned);
    ad.extent = make_cudaExtent(size_t(td.Width), size_t(td.Height), 0);
    ad.numLevels = 1;
    e = cudaExternalMemoryGetMappedMipmappedArray(&m.videoMip, m.videoMem, &ad);
    if (e == cudaSuccess) e = cudaGetMipmappedArrayLevel(&m.videoArr, m.videoMip, 0);
  }
  if (e != cudaSuccess) {
    LogF("renderer: CUDA could not import the video texture: %s", cudaGetErrorString(e));
    m.ReleaseVideo();
    return false;
  }
  return true;
}

Renderer::Renderer() : impl_(std::make_unique<Impl>()) {}
Renderer::~Renderer() { Shutdown(); }

bool Renderer::Init(VideoHost* host, std::string* err) {
  Impl& m = *impl_;
  m.hwnd = static_cast<HWND>(host->NativeView());
  if (FAILED(CreateDXGIFactory2(0, IID_PPV_ARGS(&m.factory)))) { if (err) *err = "CreateDXGIFactory2 failed"; return false; }

  // The adapter, picked explicitly (the monitor may be attached to another card): an NVIDIA GPU with CUDA for the
  // CUDA path, else the first hardware GPU in high-performance order (a discrete card before an integrated one) on
  // the D3D12 path.
  struct Adapter {
    IDXGIAdapter1* a;
    DXGI_ADAPTER_DESC1 d;
    int cudaDevice;  // the CUDA device on it (matched by LUID), or -1
  };
  std::vector<Adapter> adapters;
  int cudaCount = 0;
  if (cudaGetDeviceCount(&cudaCount) != cudaSuccess) cudaCount = 0;
  for (UINT i = 0;; ++i) {
    IDXGIAdapter1* a = nullptr;
    if (m.factory->EnumAdapterByGpuPreference(i, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&a)) != S_OK) break;
    DXGI_ADAPTER_DESC1 d;
    a->GetDesc1(&d);
    LogF("adapter %u: %s (vendor %04x)", i, Narrow(d.Description).c_str(), d.VendorId);
    if ((d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) || d.VendorId == 0x1414) {  // WARP / Microsoft Basic Render Driver
      a->Release();
      continue;
    }
    int cudaDevice = -1;
    for (int c = 0; c < cudaCount && cudaDevice < 0 && d.VendorId == 0x10DE; ++c) {
      cudaDeviceProp prop = {};
      if (cudaGetDeviceProperties(&prop, c) == cudaSuccess &&
          memcmp(prop.luid, &d.AdapterLuid, sizeof(d.AdapterLuid)) == 0)
        cudaDevice = c;
    }
    adapters.push_back({a, d, cudaDevice});
  }
  GpuPath path = GetSettings().gpuPath;
  const Adapter* chosen = nullptr;
  if (path != GpuPath::D3D12) {
    for (const Adapter& a : adapters)
      if (a.cudaDevice >= 0) { chosen = &a; break; }
    if (!chosen && path == GpuPath::Cuda) LogF("renderer: no NVIDIA GPU with CUDA; using the D3D12 path instead");
  }
  if (!chosen && !adapters.empty()) chosen = &adapters.front();
  if (!chosen) {
    if (err) *err = "No Direct3D 12 GPU found.";
    return false;
  }
  m.cuda = chosen->cudaDevice >= 0;
  adapterName_ = Narrow(chosen->d.Description);
  HRESULT hr = D3D12CreateDevice(chosen->a, m.cuda ? D3D_FEATURE_LEVEL_12_0 : D3D_FEATURE_LEVEL_11_0,
                                 IID_PPV_ARGS(&m.device));
  gpuDevice_ = m.cuda ? chosen->cudaDevice : 0;
  for (Adapter& a : adapters) a.a->Release();
  adapters.clear();
  chosen = nullptr;
  if (FAILED(hr)) { if (err) *err = "D3D12CreateDevice failed on " + adapterName_; return false; }

  if (m.cuda) {
    gpu::UseD3D12(nullptr);
    cudaSetDevice(gpuDevice_);
    // FFmpeg's NVDEC shares this primary context and requires blocking-sync scheduling flags.
    cudaSetDeviceFlags(cudaDeviceScheduleBlockingSync);
    cudaFree(nullptr);  // create the primary context now
  } else if (!gpu::UseD3D12(m.device)) {
    if (err) *err = "The video pipeline could not start on " + adapterName_ + " (D3D12 compute shaders failed)";
    return false;
  }

  D3D12_COMMAND_QUEUE_DESC qd = {};
  qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
  if (FAILED(m.device->CreateCommandQueue(&qd, IID_PPV_ARGS(&m.queue)))) { if (err) *err = "CreateCommandQueue failed"; return false; }
  for (auto& a : m.alloc)
    if (FAILED(m.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a)))) {
      if (err) *err = "CreateCommandAllocator failed";
      return false;
    }
  if (FAILED(m.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, m.alloc[0], nullptr, IID_PPV_ARGS(&m.list)))) {
    if (err) *err = "CreateCommandList failed";
    return false;
  }
  m.list->Close();
  m.fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  D3D12_FENCE_FLAGS fenceFlags = m.cuda ? D3D12_FENCE_FLAG_SHARED : D3D12_FENCE_FLAG_NONE;
  if (FAILED(m.device->CreateFence(0, fenceFlags, IID_PPV_ARGS(&m.frameFence))) ||
      FAILED(m.device->CreateFence(0, fenceFlags, IID_PPV_ARGS(&m.uploadFence)))) {
    if (err) *err = "CreateFence failed";
    return false;
  }
  if (m.cuda) {
    m.frameSem = ImportFence(m.device, m.frameFence);
    m.uploadSem = ImportFence(m.device, m.uploadFence);
    if (!m.frameSem || !m.uploadSem) { if (err) *err = "CUDA could not import the D3D12 fences"; return false; }
  }

  BOOL allowTearing = FALSE;
  m.factory->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &allowTearing, sizeof(allowTearing));
  tearing_ = allowTearing != FALSE;
  m.swapFlags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT | (tearing_ ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0);

  DXGI_SWAP_CHAIN_DESC1 sd = {};
  sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  sd.SampleDesc.Count = 1;
  sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
  sd.BufferCount = kBuffers;
  sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
  sd.Scaling = DXGI_SCALING_NONE;
  sd.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
  sd.Flags = m.swapFlags;
  IDXGISwapChain1* sc1 = nullptr;
  hr = m.factory->CreateSwapChainForHwnd(m.queue, m.hwnd, &sd, nullptr, nullptr, &sc1);
  if (FAILED(hr)) { if (err) *err = "CreateSwapChainForHwnd failed"; return false; }
  sc1->QueryInterface(IID_PPV_ARGS(&m.swap));
  sc1->Release();
  m.factory->MakeWindowAssociation(m.hwnd, DXGI_MWA_NO_ALT_ENTER);
  m.swap->SetMaximumFrameLatency(1);
  m.frameWait = m.swap->GetFrameLatencyWaitableObject();

  D3D12_DESCRIPTOR_HEAP_DESC hd = {};
  hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
  hd.NumDescriptors = kBuffers;
  if (FAILED(m.device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&m.rtvHeap)))) { if (err) *err = "CreateDescriptorHeap failed"; return false; }
  m.rtvStride = m.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
  hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
  hd.NumDescriptors = 1;
  hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
  if (FAILED(m.device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&m.srvHeap)))) { if (err) *err = "CreateDescriptorHeap failed"; return false; }
  m.CreateRenderTargets();
  if (m.cuda) LogF("renderer: D3D12 on %s, CUDA device %d, tearing %d", adapterName_.c_str(), gpuDevice_, int(tearing_));
  else LogF("renderer: D3D12 on %s, pipeline on D3D12 compute, tearing %d", adapterName_.c_str(), int(tearing_));
  return true;
}

void Renderer::Shutdown() {
  Impl& m = *impl_;
  if (m.list && m.recording) { m.list->Close(); m.recording = false; }
  m.WaitIdle();
  SafeRelease(m.pso);
  SafeRelease(m.rootSig);
  m.ReleaseVideo();
  if (m.frameSem) { cudaDestroyExternalSemaphore(m.frameSem); m.frameSem = nullptr; }
  if (m.uploadSem) { cudaDestroyExternalSemaphore(m.uploadSem); m.uploadSem = nullptr; }
  if (!m.cuda) gpu::UseD3D12(nullptr);  // after the pipeline freed everything; the backend lets go of the device
  m.ReleaseRenderTargets();
  SafeRelease(m.srvHeap);
  SafeRelease(m.rtvHeap);
  if (m.frameWait) { CloseHandle(m.frameWait); m.frameWait = nullptr; }
  SafeRelease(m.swap);
  SafeRelease(m.list);
  for (auto& a : m.alloc) SafeRelease(a);
  SafeRelease(m.uploadFence);
  SafeRelease(m.frameFence);
  if (m.fenceEvent) { CloseHandle(m.fenceEvent); m.fenceEvent = nullptr; }
  SafeRelease(m.queue);
  SafeRelease(m.device);
  SafeRelease(m.factory);
  m.cuda = false;
  m.frameValue = m.uploadValue = m.uploadWaited = 0;
  for (auto& v : m.allocDone) v = 0;
  hasVideo_ = false;
}

void* Renderer::NativeDevice() const { return impl_->device; }

void Renderer::Resize(int w, int h) {
  Impl& m = *impl_;
  if (!m.swap || w <= 0 || h <= 0) return;
  if (m.recording) { m.list->Close(); m.recording = false; }
  m.WaitIdle();  // the back buffers must be idle before they are released
  m.ReleaseRenderTargets();
  m.swap->ResizeBuffers(0, UINT(w), UINT(h), DXGI_FORMAT_UNKNOWN, m.swapFlags);
  m.CreateRenderTargets();
}

void* Renderer::FrameWaitHandle() const { return impl_->frameWait; }

void Renderer::BeginFrame(float r, float g, float b) {
  Impl& m = *impl_;
  if (!m.swap) return;
  if (m.recording) { m.list->Close(); m.recording = false; }  // a frame that was never presented
  m.backIndex = m.swap->GetCurrentBackBufferIndex();
  ID3D12CommandAllocator* al = m.alloc[m.backIndex];
  if (m.frameFence->GetCompletedValue() < m.allocDone[m.backIndex]) {
    m.frameFence->SetEventOnCompletion(m.allocDone[m.backIndex], m.fenceEvent);
    WaitForSingleObject(m.fenceEvent, 1000);
  }
  al->Reset();
  m.list->Reset(al, nullptr);
  m.recording = true;

  D3D12_RESOURCE_BARRIER br = {};
  br.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
  br.Transition.pResource = m.back[m.backIndex];
  br.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
  br.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
  br.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
  m.list->ResourceBarrier(1, &br);

  D3D12_CPU_DESCRIPTOR_HANDLE rtv = m.rtvHeap->GetCPUDescriptorHandleForHeapStart();
  rtv.ptr += SIZE_T(m.backIndex) * m.rtvStride;
  const float c[4] = {r, g, b, 1.0f};
  m.list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
  m.list->ClearRenderTargetView(rtv, c, 0, nullptr);
}

Renderer::PresentResult Renderer::Present(bool vsync) {
  Impl& m = *impl_;
  if (!m.swap) return PresentResult::Error;
  if (!m.recording) BeginFrame(0, 0, 0);

  D3D12_RESOURCE_BARRIER br = {};
  br.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
  br.Transition.pResource = m.back[m.backIndex];
  br.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
  br.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
  br.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
  m.list->ResourceBarrier(1, &br);
  m.list->Close();
  m.recording = false;

  // Draw only after the upload has finished writing the video texture.
  if (m.uploadValue > m.uploadWaited) {
    m.queue->Wait(m.uploadFence, m.uploadValue);
    m.uploadWaited = m.uploadValue;
  }
  ID3D12CommandList* lists[] = {m.list};
  m.queue->ExecuteCommandLists(1, lists);

  UINT flags = 0;
  if (!vsync && tearing_) flags |= DXGI_PRESENT_ALLOW_TEARING;
  HRESULT hr = m.swap->Present(vsync ? 1 : 0, flags);
  m.queue->Signal(m.frameFence, ++m.frameValue);
  m.allocDone[m.backIndex] = m.frameValue;
  if (hr == DXGI_STATUS_OCCLUDED) return PresentResult::Occluded;
  return FAILED(hr) ? PresentResult::Error : PresentResult::Ok;
}

bool Renderer::UploadVideo(const GpuImage& img, GpuStream stream) {
  Impl& m = *impl_;
  if (!img.Valid() || !m.device) return false;
  if (!m.videoTex || videoW_ != img.width || videoH_ != img.height) {
    if (m.recording) { m.list->Close(); m.recording = false; }
    m.WaitIdle();
    m.ReleaseVideo();
    videoW_ = videoH_ = 0;
    hasVideo_ = false;

    D3D12_HEAP_PROPERTIES hp = {};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC td = {};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = UINT64(img.width);
    td.Height = UINT(img.height);
    td.DepthOrArraySize = 1;
    td.MipLevels = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    D3D12_HEAP_FLAGS heapFlags = m.cuda ? D3D12_HEAP_FLAG_SHARED : D3D12_HEAP_FLAG_NONE;
    if (FAILED(m.device->CreateCommittedResource(&hp, heapFlags, &td, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                 IID_PPV_ARGS(&m.videoTex)))) {
      LogF("renderer: could not create the %dx%d video texture", img.width, img.height);
      return false;
    }
    m.device->CreateShaderResourceView(m.videoTex, nullptr, m.srvHeap->GetCPUDescriptorHandleForHeapStart());
    if (m.cuda && !ImportVideo(m, td)) return false;
    videoW_ = img.width;
    videoH_ = img.height;
  }

  if (!m.cuda) {
    // The copy runs on the pipeline's stream (a compute queue of this device), ordered by the same two fences.
    if (!gpu_d3d12::Wait(stream, m.frameFence, m.frameValue)) return false;
    bool ok = gpu_d3d12::CopyImageToTexture(img, m.videoTex, stream);
    if (!gpu_d3d12::Signal(stream, m.uploadFence, ++m.uploadValue)) return false;
    if (ok) hasVideo_ = true;
    return ok;
  }

  // Don't overwrite the texture while a submitted frame may still read it.
  cudaExternalSemaphoreWaitParams wp = {};
  wp.params.fence.value = m.frameValue;
  if (cudaWaitExternalSemaphoresAsync(&m.frameSem, &wp, 1, stream) != cudaSuccess) return false;
  cudaError_t e = cudaMemcpy2DToArrayAsync(m.videoArr, 0, 0, img.ptr, img.pitch, size_t(img.width) * 4,
                                           size_t(img.height), cudaMemcpyDeviceToDevice, stream);
  cudaExternalSemaphoreSignalParams sp = {};
  sp.params.fence.value = ++m.uploadValue;
  if (cudaSignalExternalSemaphoresAsync(&m.uploadSem, &sp, 1, stream) != cudaSuccess) return false;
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
// The scaler parameters are root constants (b0).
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

bool Renderer::Impl::EnsureBlit() {
  if (rootSig && pso) return true;
  if (blitFailed) return false;
  blitFailed = true;  // cleared on success

  D3D12_DESCRIPTOR_RANGE range = {};
  range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
  range.NumDescriptors = 1;
  D3D12_ROOT_PARAMETER params[2] = {};
  params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
  params[0].Constants.Num32BitValues = 4;
  params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
  params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  params[1].DescriptorTable.NumDescriptorRanges = 1;
  params[1].DescriptorTable.pDescriptorRanges = &range;
  params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
  D3D12_ROOT_SIGNATURE_DESC rd = {};
  rd.NumParameters = 2;
  rd.pParameters = params;
  ID3DBlob *sig = nullptr, *errb = nullptr;
  if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &errb))) {
    LogF("renderer: root signature: %s", errb ? (const char*)errb->GetBufferPointer() : "?");
    SafeRelease(errb);
    return false;
  }
  HRESULT hr = device->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(), IID_PPV_ARGS(&rootSig));
  SafeRelease(sig);
  if (FAILED(hr)) return false;

  ID3DBlob *vsb = nullptr, *psb = nullptr;
  auto compile = [&](const char* entry, const char* target, ID3DBlob** out) {
    HRESULT h = D3DCompile(kBlitHlsl, sizeof(kBlitHlsl) - 1, "blit", nullptr, nullptr, entry, target,
                           D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, out, &errb);
    if (FAILED(h)) {
      LogF("renderer: blit %s compile failed: %s", entry, errb ? (const char*)errb->GetBufferPointer() : "?");
      SafeRelease(errb);
      return false;
    }
    return true;
  };
  bool ok = compile("vs", "vs_5_0", &vsb) && compile("ps", "ps_5_0", &psb);
  if (ok) {
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = {};
    pd.pRootSignature = rootSig;
    pd.VS = {vsb->GetBufferPointer(), vsb->GetBufferSize()};
    pd.PS = {psb->GetBufferPointer(), psb->GetBufferSize()};
    pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pd.SampleMask = UINT_MAX;
    pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pd.RasterizerState.DepthClipEnable = TRUE;
    pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pd.NumRenderTargets = 1;
    pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    pd.SampleDesc.Count = 1;
    ok = SUCCEEDED(device->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pso)));
    if (!ok) LogF("renderer: CreateGraphicsPipelineState failed");
  }
  SafeRelease(vsb);
  SafeRelease(psb);
  if (!ok) return false;
  blitFailed = false;
  return true;
}

void Renderer::DrawVideo(float x0, float y0, float x1, float y1) {
  Impl& m = *impl_;
  // Whole pixels, so a 1:1 video lands exactly on the screen's pixels instead of half a pixel off (blurred).
  x0 = std::round(x0); y0 = std::round(y0); x1 = std::round(x1); y1 = std::round(y1);
  if (!m.recording || !hasVideo_ || !m.videoTex || x1 <= x0 || y1 <= y0 || videoW_ <= 0 || videoH_ <= 0 ||
      !m.EnsureBlit())
    return;
  // Shrinking by more than 8x would need a huge filter; past that it just skips pixels.
  float cb[4] = {float(videoW_), float(videoH_), std::clamp((x1 - x0) / videoW_, 0.125f, 1.0f),
                 std::clamp((y1 - y0) / videoH_, 0.125f, 1.0f)};

  // The upload wrote the texture on another queue (or in CUDA): take it from COMMON for the draw and give it back.
  D3D12_RESOURCE_BARRIER br = {};
  br.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
  br.Transition.pResource = m.videoTex;
  br.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
  br.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
  br.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
  m.list->ResourceBarrier(1, &br);

  D3D12_VIEWPORT vp = {x0, y0, x1 - x0, y1 - y0, 0.0f, 1.0f};
  D3D12_RECT sc = {LONG(x0), LONG(y0), LONG(x1), LONG(y1)};
  m.list->SetGraphicsRootSignature(m.rootSig);
  m.list->SetPipelineState(m.pso);
  m.list->SetDescriptorHeaps(1, &m.srvHeap);
  m.list->SetGraphicsRoot32BitConstants(0, 4, cb, 0);
  m.list->SetGraphicsRootDescriptorTable(1, m.srvHeap->GetGPUDescriptorHandleForHeapStart());
  m.list->RSSetViewports(1, &vp);
  m.list->RSSetScissorRects(1, &sc);
  m.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  m.list->DrawInstanced(3, 1, 0, 0);

  std::swap(br.Transition.StateBefore, br.Transition.StateAfter);
  m.list->ResourceBarrier(1, &br);
}
