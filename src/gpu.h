#pragma once
// The GPU the engine runs on and the image type its stages pass around.
//
// Two backends, picked once by Renderer::Init (settings: gpuPreference):
//   Cuda   NVIDIA with CUDA: NVDEC decode, CUDA kernels (kernels.cu), NVIDIA Video Effects (VFG frame generation, VSR).
//   D3D11  any other GPU, or an NVIDIA GPU without CUDA: D3D11VA decode, compute shaders (d3dproc.cpp), and AMD AMF FRC
//          frame generation (amdfg.cpp) when the AMD runtime is installed.
// Both present through the same D3D11 swap chain (renderer.cpp).
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>

struct ID3D11Device;
struct ID3D11DeviceContext;
struct ID3D11Texture2D;
struct ID3D11ShaderResourceView;
struct ID3D11UnorderedAccessView;

enum class GpuBackend { None, Cuda, D3D11 };

namespace gpu_detail {
extern std::atomic<GpuBackend> g_backend;
}

inline GpuBackend ActiveBackend() { return gpu_detail::g_backend.load(std::memory_order_relaxed); }
inline bool UsingCuda() { return ActiveBackend() == GpuBackend::Cuda; }
inline bool UsingD3D11() { return ActiveBackend() == GpuBackend::D3D11; }
const char* BackendName(GpuBackend b);

// Called by the renderer. The D3D11 backend shares the renderer's device with the decoder, the pipeline and frame
// generation (the renderer keeps ownership).
void SetCudaBackend();
void SetD3D11Backend(ID3D11Device* device, ID3D11DeviceContext* context);
void ClearBackend();
ID3D11Device* GpuDevice();          // D3D11 backend only
ID3D11DeviceContext* GpuContext();  // the immediate context: hold GpuLock while using it

// The D3D11 immediate context is single-threaded, but the D3D11 backend uses it from the engine thread (present,
// frame generation), the media / capture thread (decode, convert, compare) and FFmpeg's D3D11VA decoder. Everything
// that touches it holds this (recursive) lock. With the CUDA backend GpuLock does nothing.
std::recursive_mutex& GpuMutex();

class GpuLock {
 public:
  GpuLock() : locked_(UsingD3D11()) { if (locked_) GpuMutex().lock(); }
  ~GpuLock() { if (locked_) GpuMutex().unlock(); }
  GpuLock(const GpuLock&) = delete;
  GpuLock& operator=(const GpuLock&) = delete;

 private:
  bool locked_;
};

// The inverse, for waits inside a locked region: lets the other threads use the GPU meanwhile.
class GpuUnlock {
 public:
  GpuUnlock() : unlocked_(UsingD3D11()) { if (unlocked_) GpuMutex().unlock(); }
  ~GpuUnlock() { if (unlocked_) GpuMutex().lock(); }
  GpuUnlock(const GpuUnlock&) = delete;
  GpuUnlock& operator=(const GpuUnlock&) = delete;

 private:
  bool unlocked_;
};

struct ColorParams {
  bool bt709 = true;      // else BT.601
  bool fullRange = false;
};

// An RGBA8 image on the GPU.
//   CUDA backend:  pitch-linear device memory (ptr, pitch).
//   D3D11 backend: an R8G8B8A8_UNORM texture with shader resource and unordered access views.
// Copies are shallow: Free releases the image for every copy (the stages keep one owner per image).
struct GpuImage {
  uint8_t* ptr = nullptr;
  size_t pitch = 0;
  ID3D11Texture2D* tex = nullptr;
  ID3D11ShaderResourceView* srv = nullptr;
  ID3D11UnorderedAccessView* uav = nullptr;
  int width = 0, height = 0;

  bool Alloc(int w, int h);
  void Free();
  bool Valid() const { return ptr != nullptr || tex != nullptr; }
};
