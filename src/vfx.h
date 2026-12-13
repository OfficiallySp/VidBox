#pragma once
// Frame generation and super resolution, from one of these backends:
//   vfx_nvidia.cpp           NVIDIA Video Effects SDK (Video Frame Generation, Video Super Resolution), on the CUDA
//                            path. Windows, and Linux when built with the Linux SDK (VIDBOX_NVVFX_DIR).
//   platform/win32/vfx_amd.cpp  AMD Advanced Media Framework FRC (frame generation only), on the Windows D3D12 path.
//   vfx_apple.mm             VideoToolbox frame processing (frame rate conversion, super resolution). macOS 15.4+.
// macOS compiles vfx_apple.mm alone. Windows and Linux compile vfx_select.cpp, which picks the backend for the GPU
// path in use (gpu::ActiveBackend) from those built in, or reports both features unavailable.
#include "gpu/kernels.h"

#include <cstdint>
#include <memory>
#include <string>

// Loads the backend's runtime. Returns false if it is missing (the features are then disabled).
bool VfxInitLibrary(std::string* sdkDirOut);
// Where the runtime was found, or the backend's name when it has no folder (Apple, AMD).
const std::string& VfxSdkDir();
// "NVIDIA Video Effects", "AMD FRC", "Apple VideoToolbox" or "" (none).
const char* VfxBackendName();
// 0 if frame generation makes any timestep. Else it only makes the frames at k/N between two inputs (AMD FRC: N = 2,
// the midpoint), so the output runs at N times the input rate whatever the target.
int VfxFrameGenFixedSteps();
// Whether the backend has super resolution (AMD has none).
bool VfxHasSuperRes();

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
  // Generates into an internal output image; returns it (valid until the next Run). The ids name the inputs' content
  // (the same picture always comes with the same id, and later pictures have larger ids): a backend that keeps its
  // own history (AMD) uses them to see whether `prev` is the picture it was given last.
  const GpuImage* Run(const GpuImage& prev, uint64_t prevId, const GpuImage& next, uint64_t nextId, float t,
                      bool shotChange);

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
