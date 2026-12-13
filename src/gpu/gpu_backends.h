#pragma once
// Windows builds two implementations of gpu.h and kernels.h, each in its own namespace:
//   gpu_cuda   gpu_cuda.cpp + kernels.cu
//   gpu_d3d12  platform/win32/gpu_d3d12.cpp
// platform/win32/gpu_select.cpp implements gpu.h and kernels.h by forwarding to the one in use.
#include "kernels.h"

#define VB_GPU_BACKEND_API                                                                                       \
  const char* BackendName();                                                                                     \
  bool SetDevice(int device);                                                                                    \
  GpuStream CreateStream();                                                                                      \
  void DestroyStream(GpuStream s);                                                                               \
  bool Sync(GpuStream s);                                                                                        \
  void* Alloc(size_t bytes);                                                                                     \
  bool AllocPitch(void** ptr, size_t* pitch, size_t rowBytes, size_t rows);                                      \
  void Free(void* ptr);                                                                                          \
  void* AllocHost(size_t bytes);                                                                                 \
  void FreeHost(void* ptr);                                                                                      \
  bool Copy1D(void* dst, const void* src, size_t bytes, gpu::Copy kind, GpuStream s);                            \
  bool Copy2D(void* dst, size_t dstPitch, const void* src, size_t srcPitch, size_t rowBytes, size_t rows,        \
              gpu::Copy kind, GpuStream s);                                                                      \
  bool Memset1D(void* dst, int value, size_t bytes, GpuStream s);                                                \
  bool Memset2D(void* dst, size_t pitch, int value, size_t rowBytes, size_t rows, GpuStream s);                  \
  void LaunchNv12ToRgba(const uint8_t* y, int yPitch, const uint8_t* uv, int uvPitch, GpuImage& out,             \
                        ColorParams cp, GpuStream s);                                                            \
  void LaunchI420ToRgba(const uint8_t* y, int yPitch, const uint8_t* u, int uPitch, const uint8_t* v, int vPitch, \
                        GpuImage& out, ColorParams cp, GpuStream s);                                             \
  void LaunchI422ToRgba(const uint8_t* y, int yPitch, const uint8_t* u, int uPitch, const uint8_t* v, int vPitch, \
                        GpuImage& out, ColorParams cp, GpuStream s);                                             \
  void LaunchPacked422ToRgba(const uint8_t* src, int pitch, bool uyvy, GpuImage& out, ColorParams cp,            \
                             GpuStream s);                                                                       \
  void LaunchBgraToRgba(const uint8_t* src, int pitch, bool bottomUp, GpuImage& out, GpuStream s);               \
  int LaunchFrameDiff(const GpuImage& a, const GpuImage& b, unsigned long long* result, GpuStream s);

namespace gpu_cuda {
VB_GPU_BACKEND_API
}

namespace gpu_d3d12 {
VB_GPU_BACKEND_API
}

#undef VB_GPU_BACKEND_API
