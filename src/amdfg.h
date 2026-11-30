#pragma once
// AMD frame generation: the FRC (frame rate conversion) component of AMD's Advanced Media Framework, the video frame
// interpolation behind AMD Fluid Motion Video. Its runtime (amfrt64.dll) is installed with the AMD graphics driver,
// so there is nothing to download. Runs on the D3D11 backend's device (gpu.h).
//
// FRC is a stream filter: it keeps the previous input and returns the frame halfway between it and the new one. So
// unlike NVIDIA VFG it can't produce an arbitrary timestep: at most one generated frame per real one (2x).
#include "framegen.h"

#include <string>

// Loads the AMF runtime (once; thread-safe). False without an AMD driver.
bool AmfInitLibrary();
// "AMF runtime 1.4.36" (or why it isn't available) for the UI and the log.
const std::string& AmfStatus();

namespace amf {
class AMFContext;
class AMFComponent;
class AMFSurface;
}  // namespace amf

class AmdFrameGen : public FrameGenerator {
 public:
  ~AmdFrameGen() override;
  // quality: 0 Performance, 1 Balanced, 2 Quality (FRC's motion search profile). Doesn't hold GpuLock (see Init), so
  // it can run on another thread while the engine presents.
  bool Init(int width, int height, int quality, std::string* err);
  void Shutdown();

  bool Ready() const override { return frc_ != nullptr && !broken_; }
  int Width() const override { return width_; }
  int Height() const override { return height_; }
  int Quality() const override { return quality_; }
  int FixedSteps() const override { return 2; }
  const GpuImage* Run(const GpuImage& prev, uint64_t prevId, const GpuImage& next, uint64_t nextId,
                      float t) override;
  const char* Name() const override { return "AMD FRC"; }

 private:
  bool Submit(const GpuImage& img);
  amf::AMFSurface* Receive(double waitSec);  // the next output (caller releases), or nullptr
  void DropOutputs();

  amf::AMFContext* context_ = nullptr;
  amf::AMFComponent* frc_ = nullptr;
  // FRC's inputs are copies of the pipeline's frames: FRC holds on to the previous input, and the pipeline reuses its
  // slots as soon as the renderer releases them.
  static constexpr int kRing = 4;
  GpuImage ring_[kRing];
  int ringNext_ = 0;
  GpuImage out_;
  uint64_t lastId_ = 0;   // the frame FRC saw last (0: none, or FRC was reset)
  long long pts_ = 0;     // input timestamps (100 ns), just increasing
  int width_ = 0, height_ = 0, quality_ = -1;
  int failures_ = 0;      // logged up to a few times
  int misses_ = 0;        // consecutive runs without output
  bool broken_ = false;   // FRC stopped producing frames: Ready() turns false and the app shows real frames
  bool primed_ = false;   // FRC has been given its first frame twice (see Run)
};
