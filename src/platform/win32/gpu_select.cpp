// gpu.h and kernels.h on Windows: forwards each call to the backend the renderer picked (gpu_backends.h). CUDA until
// the renderer calls UseD3D12 with its device, which it does before the pipeline makes any GPU call.
#include "gpu/gpu_backends.h"
#include "gpu_d3d12.h"

#include <atomic>

namespace {
std::atomic<bool> g_d3d12{false};
}  // namespace

#define VB_FORWARD(call) (g_d3d12.load(std::memory_order_relaxed) ? gpu_d3d12::call : gpu_cuda::call)

namespace gpu {

Backend ActiveBackend() { return g_d3d12.load() ? Backend::D3D12 : Backend::Cuda; }

const char* BackendName() { return VB_FORWARD(BackendName()); }

bool UseD3D12(void* d3d12Device) {
  auto* dev = static_cast<ID3D12Device*>(d3d12Device);
  if (!dev) {
    g_d3d12 = false;
    return gpu_d3d12::Activate(nullptr);
  }
  if (!gpu_d3d12::Activate(dev)) return false;
  g_d3d12 = true;
  return true;
}

bool SetDevice(int device) { return VB_FORWARD(SetDevice(device)); }
GpuStream CreateStream() { return VB_FORWARD(CreateStream()); }
void DestroyStream(GpuStream s) { VB_FORWARD(DestroyStream(s)); }
bool Sync(GpuStream s) { return VB_FORWARD(Sync(s)); }

void* Alloc(size_t bytes) { return VB_FORWARD(Alloc(bytes)); }
bool AllocPitch(void** ptr, size_t* pitch, size_t rowBytes, size_t rows) {
  return VB_FORWARD(AllocPitch(ptr, pitch, rowBytes, rows));
}
void Free(void* ptr) { VB_FORWARD(Free(ptr)); }
void* AllocHost(size_t bytes) { return VB_FORWARD(AllocHost(bytes)); }
void FreeHost(void* ptr) { VB_FORWARD(FreeHost(ptr)); }

bool Copy1D(void* dst, const void* src, size_t bytes, Copy kind, GpuStream s) {
  return VB_FORWARD(Copy1D(dst, src, bytes, kind, s));
}
bool Copy2D(void* dst, size_t dstPitch, const void* src, size_t srcPitch, size_t rowBytes, size_t rows, Copy kind,
            GpuStream s) {
  return VB_FORWARD(Copy2D(dst, dstPitch, src, srcPitch, rowBytes, rows, kind, s));
}
bool Memset1D(void* dst, int value, size_t bytes, GpuStream s) { return VB_FORWARD(Memset1D(dst, value, bytes, s)); }
bool Memset2D(void* dst, size_t pitch, int value, size_t rowBytes, size_t rows, GpuStream s) {
  return VB_FORWARD(Memset2D(dst, pitch, value, rowBytes, rows, s));
}

}  // namespace gpu

void LaunchNv12ToRgba(const uint8_t* y, int yPitch, const uint8_t* uv, int uvPitch, GpuImage& out, ColorParams cp,
                      GpuStream s) {
  VB_FORWARD(LaunchNv12ToRgba(y, yPitch, uv, uvPitch, out, cp, s));
}

void LaunchI420ToRgba(const uint8_t* y, int yPitch, const uint8_t* u, int uPitch, const uint8_t* v, int vPitch,
                      GpuImage& out, ColorParams cp, GpuStream s) {
  VB_FORWARD(LaunchI420ToRgba(y, yPitch, u, uPitch, v, vPitch, out, cp, s));
}

void LaunchI422ToRgba(const uint8_t* y, int yPitch, const uint8_t* u, int uPitch, const uint8_t* v, int vPitch,
                      GpuImage& out, ColorParams cp, GpuStream s) {
  VB_FORWARD(LaunchI422ToRgba(y, yPitch, u, uPitch, v, vPitch, out, cp, s));
}

void LaunchPacked422ToRgba(const uint8_t* src, int pitch, bool uyvy, GpuImage& out, ColorParams cp, GpuStream s) {
  VB_FORWARD(LaunchPacked422ToRgba(src, pitch, uyvy, out, cp, s));
}

void LaunchBgraToRgba(const uint8_t* src, int pitch, bool bottomUp, GpuImage& out, GpuStream s) {
  VB_FORWARD(LaunchBgraToRgba(src, pitch, bottomUp, out, s));
}

int LaunchFrameDiff(const GpuImage& a, const GpuImage& b, unsigned long long* result, GpuStream s) {
  return VB_FORWARD(LaunchFrameDiff(a, b, result, s));
}
