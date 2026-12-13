#pragma once
// The D3D12 backend of gpu.h (gpu_d3d12.cpp), beyond gpu.h: for the stages that share its device and record work on
// its streams (the renderer, D3D12VA decoding and AMD frame generation).
#include "gpu/kernels.h"

#include <d3d12.h>

namespace gpu_d3d12 {

// Starts the backend on `device` (compiling its kernels), or stops it (nullptr). Called through gpu::UseD3D12.
bool Activate(ID3D12Device* device);
// The device it runs on, or nullptr when it is off.
ID3D12Device* Device();

// Copies an RGBA8 image into an R8G8B8A8 texture of the same size, or a texture into an image. The texture is used in
// the COMMON state and left in it (a texture with ALLOW_SIMULTANEOUS_ACCESS needs no transitions). Queued on s.
bool CopyImageToTexture(const GpuImage& img, ID3D12Resource* tex, GpuStream s);
bool CopyTextureToImage(ID3D12Resource* tex, GpuImage& img, GpuStream s);

// Where CopyNv12ToBuffer puts an NV12 texture's planes: Y at offset 0, interleaved UV at uvOffset (bytes from the
// start of the destination).
struct Nv12Layout {
  size_t bytes = 0;
  size_t yPitch = 0, uvOffset = 0, uvPitch = 0;
};
Nv12Layout Nv12LayoutOf(ID3D12Resource* tex);
// Copies both planes of array slice `slice` of an NV12 texture (in the COMMON state) into device memory at `dst`,
// which must be the start of an allocation of at least Nv12LayoutOf(tex).bytes. Queued on s.
bool CopyNv12ToBuffer(ID3D12Resource* tex, unsigned slice, void* dst, GpuStream s);

// A GPU-side wait for, or signal of, `fence` in s's order (the work queued on s so far is submitted first).
bool Wait(GpuStream s, ID3D12Fence* fence, UINT64 value);
bool Signal(GpuStream s, ID3D12Fence* fence, UINT64 value);

}  // namespace gpu_d3d12
