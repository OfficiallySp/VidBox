#pragma once
// The backends vfx_select.cpp picks from (vfx.h): what each implements, and its entry in the list.
#include "vfx.h"

#include <cstdint>
#include <memory>
#include <string>

class FrameGenBackend {
 public:
  virtual ~FrameGenBackend() = default;
  // Shuts down (in the destructor too) on failure.
  virtual bool Init(int width, int height, int quality, GpuStream stream, std::string* err) = 0;
  // May turn false after Init, when the backend stops producing frames: the app then shows real frames.
  virtual bool Ready() const = 0;
  virtual const GpuImage* Run(const GpuImage& prev, uint64_t prevId, const GpuImage& next, uint64_t nextId, float t,
                              bool shotChange) = 0;
};

class SuperResBackend {
 public:
  virtual ~SuperResBackend() = default;
  virtual bool Init(int inW, int inH, int outW, int outH, int mode, GpuStream stream, std::string* err) = 0;
  virtual bool Run(const GpuImage& in, GpuImage& out) = 0;
};

struct VfxBackend {
  const char* name;                          // VfxBackendName
  bool (*initLibrary)(std::string* dirOut);  // VfxInitLibrary (only called while this backend is the active one)
  const std::string& (*location)();          // VfxSdkDir
  int fixedSteps;                            // VfxFrameGenFixedSteps
  std::unique_ptr<FrameGenBackend> (*makeFrameGen)();
  std::unique_ptr<SuperResBackend> (*makeSuperRes)();  // nullptr: no super resolution
};

#if defined(VIDBOX_HAVE_NVVFX)
extern const VfxBackend kNvidiaVfx;  // vfx_nvidia.cpp, CUDA path
#endif
#if defined(VIDBOX_HAVE_AMF)
extern const VfxBackend kAmdVfx;  // platform/win32/vfx_amd.cpp, D3D12 path
#endif
