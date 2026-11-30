#include "gpu.h"
#include "common.h"

#include <windows.h>
#include <d3d11.h>
#include <cuda_runtime.h>

namespace gpu_detail {
std::atomic<GpuBackend> g_backend{GpuBackend::None};
}

static ID3D11Device* g_device = nullptr;
static ID3D11DeviceContext* g_context = nullptr;

const char* BackendName(GpuBackend b) {
  switch (b) {
    case GpuBackend::Cuda: return "cuda";
    case GpuBackend::D3D11: return "d3d11";
    default: return "";
  }
}

void SetCudaBackend() {
  g_device = nullptr;
  g_context = nullptr;
  gpu_detail::g_backend = GpuBackend::Cuda;
}

void SetD3D11Backend(ID3D11Device* device, ID3D11DeviceContext* context) {
  g_device = device;
  g_context = context;
  gpu_detail::g_backend = GpuBackend::D3D11;
}

void ClearBackend() {
  gpu_detail::g_backend = GpuBackend::None;
  g_device = nullptr;
  g_context = nullptr;
}

ID3D11Device* GpuDevice() { return g_device; }
ID3D11DeviceContext* GpuContext() { return g_context; }

std::recursive_mutex& GpuMutex() {
  static std::recursive_mutex m;
  return m;
}

template <typename T>
static void SafeRelease(T*& p) {
  if (p) { p->Release(); p = nullptr; }
}

bool GpuImage::Alloc(int w, int h) {
  if (Valid() && width == w && height == h) return true;
  Free();
  if (w <= 0 || h <= 0) return false;
  if (UsingD3D11()) {
    ID3D11Device* dev = GpuDevice();
    if (!dev) return false;
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = UINT(w);
    td.Height = UINT(h);
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    // Render target too: AMF wraps these as frame generation inputs and outputs.
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_RENDER_TARGET;
    // Device methods are free-threaded: no GpuLock needed to create resources.
    if (FAILED(dev->CreateTexture2D(&td, nullptr, &tex)) || FAILED(dev->CreateShaderResourceView(tex, nullptr, &srv)) ||
        FAILED(dev->CreateUnorderedAccessView(tex, nullptr, &uav))) {
      LogF("gpu: could not create a %dx%d image", w, h);
      Free();
      return false;
    }
  } else {
    if (cudaMallocPitch(reinterpret_cast<void**>(&ptr), &pitch, size_t(w) * 4, size_t(h)) != cudaSuccess) {
      ptr = nullptr;
      return false;
    }
  }
  width = w;
  height = h;
  return true;
}

void GpuImage::Free() {
  if (ptr) cudaFree(ptr);
  ptr = nullptr;
  pitch = 0;
  SafeRelease(uav);
  SafeRelease(srv);
  SafeRelease(tex);
  width = height = 0;
}
