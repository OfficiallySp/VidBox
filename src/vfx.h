#pragma once
// Frame generation and super resolution. One backend is compiled in:
//   vfx_nvidia.cpp  NVIDIA Video Effects SDK (Video Frame Generation, Video Super Resolution). Windows, and Linux
//                   when built with the Linux SDK (VIDBOX_NVVFX_DIR).
//   vfx_apple.mm    VideoToolbox frame processing (frame rate conversion, super resolution). macOS 15.4 and later.
//   vfx_none.cpp    Neither: both features report themselves unavailable.
#include "gpu/kernels.h"

#include <memory>
#include <string>

// Loads the backend's runtime. Returns false if it is missing (the features are then disabled).
bool VfxInitLibrary(std::string* sdkDirOut);
// Where the runtime was found, or the backend's name when it has no folder (Apple).
const std::string& VfxSdkDir();
// "NVIDIA Video Effects", "Apple VideoToolbox" or "" (none).
const char* VfxBackendName();

// Synthesizes a frame between two inputs at timestep t in (0,1).
class FrameGen {
 public:
  FrameGen();
  ~FrameGen();
  bool Init(int width, int height, int quality, GpuStream stream, std::string* err);
  void Shutdown();
  bool Ready() const;
  int Width() const { return width_; }
  int Height() const { return height_; }
  int Quality() const { return quality_; }
  // Generates into an internal output image; returns it (valid until the next Run).
  const GpuImage* Run(const GpuImage& prev, const GpuImage& next, float t, bool shotChange);

  struct Impl;

 private:
  std::unique_ptr<Impl> impl_;
  int width_ = 0, height_ = 0, quality_ = -1;
};

// Upscaling (plus artifact reduction modes on NVIDIA).
struct VsrModeInfo { int value; const char* name; bool sameSize; };
extern const VsrModeInfo kVsrModes[];
extern const int kVsrModeCount;

class SuperRes {
 public:
  SuperRes();
  ~SuperRes();
  // outW x outH is what was asked for; a backend with fixed scale factors may pick another size (OutWidth/Height).
  bool Init(int inW, int inH, int outW, int outH, int mode, GpuStream stream, std::string* err);
  void Shutdown();
  bool Ready() const;
  bool Matches(int inW, int inH, int outW, int outH, int mode) const {
    return Ready() && inW == inW_ && inH == inH_ && outW == reqW_ && outH == reqH_ && mode == mode_;
  }
  int OutWidth() const { return outW_; }
  int OutHeight() const { return outH_; }
  // `out` must be OutWidth() x OutHeight().
  bool Run(const GpuImage& in, GpuImage& out);

  struct Impl;

 private:
  std::unique_ptr<Impl> impl_;
  int inW_ = 0, inH_ = 0, reqW_ = 0, reqH_ = 0, outW_ = 0, outH_ = 0, mode_ = -1;
};
