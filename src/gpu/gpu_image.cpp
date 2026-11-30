#include "kernels.h"

bool GpuImage::Alloc(int w, int h) {
  if (ptr && width == w && height == h) return true;
  Free();
  void* p = nullptr;
  if (!gpu::AllocPitch(&p, &pitch, size_t(w) * 4, size_t(h))) {
    ptr = nullptr;
    pitch = 0;
    return false;
  }
  ptr = static_cast<uint8_t*>(p);
  width = w;
  height = h;
  return true;
}

void GpuImage::Free() {
  if (ptr) gpu::Free(ptr);
  ptr = nullptr;
  pitch = 0;
  width = height = 0;
}
