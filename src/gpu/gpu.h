#pragma once
// The GPU the video pipeline runs on, behind one small API:
//   CUDA   (Windows, Linux)  gpu_cuda.cpp + kernels.cu. Device memory is CUDA memory.
//   Metal  (macOS)           gpu_metal.mm. Device memory is shared-storage MTLBuffer memory (unified memory, so
//                            the CPU can read it after Sync); kernels are Metal compute shaders.
// Pointers returned by Alloc/AllocPitch are "device pointers": pass them to the kernels and copies here. On Metal
// an offset into an allocation is also a valid device pointer.
#include <cstddef>
#include <cstdint>

#if defined(VIDBOX_GPU_CUDA)
#include <cuda_runtime.h>
typedef cudaStream_t GpuStream;
#else
struct GpuQueue;
typedef GpuQueue* GpuStream;
#endif

namespace gpu {

enum class Copy { HostToDevice, DeviceToHost, DeviceToDevice };

// "cuda" or "metal".
const char* BackendName();

bool SetDevice(int device);
GpuStream CreateStream();
void DestroyStream(GpuStream s);
// Waits until everything queued on `s` has finished.
bool Sync(GpuStream s);

void* Alloc(size_t bytes);
// Rows of `rowBytes` each, padded to a pitch the backend likes (>= rowBytes, multiple of 256 on Metal).
bool AllocPitch(void** ptr, size_t* pitch, size_t rowBytes, size_t rows);
void Free(void* ptr);
// Host memory that copies to and from the device fast (pinned on CUDA, plain on Metal).
void* AllocHost(size_t bytes);
void FreeHost(void* ptr);

bool Copy1D(void* dst, const void* src, size_t bytes, Copy kind, GpuStream s);
bool Copy2D(void* dst, size_t dstPitch, const void* src, size_t srcPitch, size_t rowBytes, size_t rows, Copy kind,
            GpuStream s);
bool Memset1D(void* dst, int value, size_t bytes, GpuStream s);
bool Memset2D(void* dst, size_t pitch, int value, size_t rowBytes, size_t rows, GpuStream s);

}  // namespace gpu
