#pragma once
// The GPU the video pipeline runs on, behind one small API:
//   CUDA   (Windows, Linux)  gpu_cuda.cpp + kernels.cu. Device memory is CUDA memory.
//   D3D12  (Windows)         platform/win32/gpu_d3d12.cpp. Device memory is D3D12 buffers (a device pointer is a GPU
//                            virtual address); kernels are compute shaders. For GPUs without CUDA (AMD, Intel).
//   Metal  (macOS)           gpu_metal.mm. Device memory is shared-storage MTLBuffer memory (unified memory, so
//                            the CPU can read it after Sync); kernels are Metal compute shaders.
// Windows builds CUDA and D3D12 and the renderer picks one at startup (UseD3D12); platform/win32/gpu_select.cpp
// forwards each call to it.
// Pointers returned by Alloc/AllocPitch are "device pointers": pass them to the kernels and copies here. An offset
// into an allocation is also a valid device pointer. Device to host copies are complete after Sync.
#include <cstddef>
#include <cstdint>

#if defined(VIDBOX_GPU_CUDA)
#include <cuda_runtime.h>
// On the D3D12 backend this holds the backend's own stream object: pass it only to gpu:: functions and stages of the
// active backend, never to CUDA.
typedef cudaStream_t GpuStream;
#else
struct GpuQueue;
typedef GpuQueue* GpuStream;
#endif

namespace gpu {

enum class Copy { HostToDevice, DeviceToHost, DeviceToDevice };

enum class Backend { Cuda, D3D12, Metal };
Backend ActiveBackend();
// "cuda", "d3d12" or "metal".
const char* BackendName();

#if defined(VIDBOX_GPU_D3D12)
// Windows: switches the pipeline to the D3D12 backend on the renderer's ID3D12Device, or back to CUDA (nullptr).
// Called by the renderer before any other gpu:: call, and again after everything allocated here has been freed.
bool UseD3D12(void* d3d12Device);
#endif

bool SetDevice(int device);
GpuStream CreateStream();
void DestroyStream(GpuStream s);
// Waits until everything queued on `s` has finished.
bool Sync(GpuStream s);

void* Alloc(size_t bytes);
// Rows of `rowBytes` each, padded to a pitch the backend likes (>= rowBytes, a multiple of 256 on Metal and D3D12).
bool AllocPitch(void** ptr, size_t* pitch, size_t rowBytes, size_t rows);
void Free(void* ptr);
// Host memory that copies to and from the device fast (pinned on CUDA, plain elsewhere).
void* AllocHost(size_t bytes);
void FreeHost(void* ptr);

bool Copy1D(void* dst, const void* src, size_t bytes, Copy kind, GpuStream s);
bool Copy2D(void* dst, size_t dstPitch, const void* src, size_t srcPitch, size_t rowBytes, size_t rows, Copy kind,
            GpuStream s);
bool Memset1D(void* dst, int value, size_t bytes, GpuStream s);
bool Memset2D(void* dst, size_t pitch, int value, size_t rowBytes, size_t rows, GpuStream s);

}  // namespace gpu
