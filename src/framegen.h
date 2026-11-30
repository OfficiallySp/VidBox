#pragma once
#include "gpu.h"

#include <cstdint>

// A frame generator, as used by the presentation loop (core.cpp, UpdateVideo):
//   NVIDIA Video Frame Generation (vfx.h, CUDA backend): any timestep between two frames.
//   AMD FRC (amdfg.h, D3D11 backend): only the midpoint, so at most one generated frame per real one (2x).
class FrameGenerator {
 public:
  virtual ~FrameGenerator() = default;
  virtual bool Ready() const = 0;
  virtual int Width() const = 0;
  virtual int Height() const = 0;
  virtual int Quality() const = 0;
  // 0: any timestep. N: only the steps k/N (AMD FRC: 2, the midpoint).
  virtual int FixedSteps() const = 0;
  // Synthesizes the frame at timestep t in (0,1) between prev and next. The ids identify the source frames (a
  // generator with state, like FRC, uses them to tell consecutive pairs from jumps). Returns an image owned by the
  // generator, valid until the next Run, or nullptr on failure.
  virtual const GpuImage* Run(const GpuImage& prev, uint64_t prevId, const GpuImage& next, uint64_t nextId,
                              float t) = 0;
  // Short name for the UI and the log: "NVIDIA VFG", "AMD FRC".
  virtual const char* Name() const = 0;
};
