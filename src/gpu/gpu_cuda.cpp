// gpu.h on CUDA (Windows, Linux).
#include "gpu.h"

namespace gpu {

static cudaMemcpyKind Kind(Copy k) {
  switch (k) {
    case Copy::HostToDevice: return cudaMemcpyHostToDevice;
    case Copy::DeviceToHost: return cudaMemcpyDeviceToHost;
    default: return cudaMemcpyDeviceToDevice;
  }
}

const char* BackendName() { return "cuda"; }

bool SetDevice(int device) { return cudaSetDevice(device) == cudaSuccess; }

GpuStream CreateStream() {
  cudaStream_t s = nullptr;
  return cudaStreamCreate(&s) == cudaSuccess ? s : nullptr;
}

void DestroyStream(GpuStream s) {
  if (s) cudaStreamDestroy(s);
}

bool Sync(GpuStream s) { return cudaStreamSynchronize(s) == cudaSuccess; }

void* Alloc(size_t bytes) {
  void* p = nullptr;
  return cudaMalloc(&p, bytes) == cudaSuccess ? p : nullptr;
}

bool AllocPitch(void** ptr, size_t* pitch, size_t rowBytes, size_t rows) {
  if (cudaMallocPitch(ptr, pitch, rowBytes, rows) == cudaSuccess) return true;
  *ptr = nullptr;
  return false;
}

void Free(void* ptr) {
  if (ptr) cudaFree(ptr);
}

void* AllocHost(size_t bytes) {
  void* p = nullptr;
  return cudaMallocHost(&p, bytes) == cudaSuccess ? p : nullptr;
}

void FreeHost(void* ptr) {
  if (ptr) cudaFreeHost(ptr);
}

bool Copy1D(void* dst, const void* src, size_t bytes, Copy kind, GpuStream s) {
  return cudaMemcpyAsync(dst, src, bytes, Kind(kind), s) == cudaSuccess;
}

bool Copy2D(void* dst, size_t dstPitch, const void* src, size_t srcPitch, size_t rowBytes, size_t rows, Copy kind,
            GpuStream s) {
  return cudaMemcpy2DAsync(dst, dstPitch, src, srcPitch, rowBytes, rows, Kind(kind), s) == cudaSuccess;
}

bool Memset1D(void* dst, int value, size_t bytes, GpuStream s) {
  return cudaMemsetAsync(dst, value, bytes, s) == cudaSuccess;
}

bool Memset2D(void* dst, size_t pitch, int value, size_t rowBytes, size_t rows, GpuStream s) {
  return cudaMemset2DAsync(dst, pitch, value, rowBytes, rows, s) == cudaSuccess;
}

}  // namespace gpu
