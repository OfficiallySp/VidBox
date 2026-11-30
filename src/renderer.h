#pragma once
// Presents the video in the host's view, paced to the display.
//   Windows  platform/win32/renderer_d3d11.cpp  D3D11 flip-model swap chain, CUDA-D3D11 interop
//   Linux    platform/linux/renderer_gl.cpp     OpenGL (GLX) on the X11 window, CUDA-OpenGL interop
//   macOS    platform/macos/renderer_metal.mm   Metal on a CAMetalLayer, reading the pipeline's buffers directly
#include "gpu/kernels.h"

#include <memory>
#include <string>

class VideoHost;

class Renderer {
 public:
  enum class PresentResult { Ok, Occluded, Error };

  Renderer();
  ~Renderer();
  bool Init(VideoHost* host, std::string* err);
  void Shutdown();
  void Resize(int w, int h);

  // A handle VideoHost::Wait can wait on until the next frame can be queued (Windows), else nullptr: Present then
  // blocks for vsync itself.
  void* FrameWaitHandle() const;
  void BeginFrame(float r, float g, float b);
  PresentResult Present(bool vsync);

  // Copies a GPU image into the display texture (recreating it on size change).
  bool UploadVideo(const GpuImage& img, GpuStream stream);
  int VideoWidth() const { return videoW_; }
  int VideoHeight() const { return videoH_; }
  bool HasVideo() const { return hasVideo_; }
  // Draws the video texture into a rectangle of the back buffer (client px). Call between BeginFrame and Present.
  void DrawVideo(float x0, float y0, float x1, float y1);
  void ClearVideo() { hasVideo_ = false; }

  // The GPU the pipeline must use (a CUDA device; 0 on Metal).
  int GpuDevice() const { return gpuDevice_; }
  const std::string& AdapterName() const { return adapterName_; }
  bool TearingSupported() const { return tearing_; }
  // Refresh rate of the display the view is on (Hz).
  double RefreshRate();

  struct Impl;

 private:
  std::unique_ptr<Impl> impl_;
  int videoW_ = 0, videoH_ = 0;
  bool hasVideo_ = false;
  int gpuDevice_ = 0;
  std::string adapterName_;
  bool tearing_ = false;
  double refreshHz_ = 60.0;
  double refreshQueried_ = 0.0;
};
