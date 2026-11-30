#pragma once
// Metal side of gpu.h, for the macOS renderer and frame processing (Objective-C++ only).
#import <Metal/Metal.h>

#include "gpu/gpu.h"

#include <mutex>

struct GpuQueue {
  id<MTLCommandQueue> queue;
  id<MTLCommandBuffer> last;  // most recently committed work
  std::mutex mu;
};

namespace gpu_metal {
id<MTLDevice> Device();
// The buffer (and byte offset into it) that a device pointer from gpu::Alloc / AllocPitch points into.
bool Resolve(const void* p, id<MTLBuffer> __strong* buffer, NSUInteger* offset);
// Commits `cb` on `s` (replacing its "last" for Sync).
void Commit(GpuStream s, id<MTLCommandBuffer> cb);
}  // namespace gpu_metal
