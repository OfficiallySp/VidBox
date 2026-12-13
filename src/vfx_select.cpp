// vfx.h on Windows and Linux: the backend for the GPU path in use (vfx_backend.h), from those built in. NVIDIA Video
// Effects on CUDA (VIDBOX_HAVE_NVVFX), AMD FRC on D3D12 (VIDBOX_HAVE_AMF); with neither, both features report
// themselves unavailable.
#include "vfx_backend.h"
#include "common.h"

namespace {

const std::string kEmpty;

const VfxBackend* Active() {
  switch (gpu::ActiveBackend()) {
#if defined(VIDBOX_HAVE_NVVFX)
    case gpu::Backend::Cuda: return &kNvidiaVfx;
#endif
#if defined(VIDBOX_HAVE_AMF)
    case gpu::Backend::D3D12: return &kAmdVfx;
#endif
    default: return nullptr;
  }
}

}  // namespace

bool VfxInitLibrary(std::string* sdkDirOut) {
  const VfxBackend* b = Active();
  if (b) return b->initLibrary(sdkDirOut);
  static bool logged = false;
  if (!logged) {
    logged = true;
    LogF("vfx: no frame generation / super resolution backend for the %s path in this build", gpu::BackendName());
  }
  if (sdkDirOut) sdkDirOut->clear();
  return false;
}

const std::string& VfxSdkDir() {
  const VfxBackend* b = Active();
  return b ? b->location() : kEmpty;
}

const char* VfxBackendName() {
  const VfxBackend* b = Active();
  return b ? b->name : "";
}

int VfxFrameGenFixedSteps() {
  const VfxBackend* b = Active();
  return b ? b->fixedSteps : 0;
}

bool VfxHasSuperRes() {
  const VfxBackend* b = Active();
  return b && b->makeSuperRes;
}

// ------------------------------------------------------------------ Frame generation

struct FrameGen::Impl {
  std::unique_ptr<FrameGenBackend> be;
};

FrameGen::FrameGen() : impl_(std::make_unique<Impl>()) {}
FrameGen::~FrameGen() { Shutdown(); }
bool FrameGen::Ready() const { return impl_->be && impl_->be->Ready(); }

void FrameGen::Shutdown() {
  impl_->be.reset();
  width_ = height_ = 0;
  quality_ = -1;
}

bool FrameGen::Init(int width, int height, int quality, GpuStream stream, std::string* err) {
  Shutdown();
  const VfxBackend* b = Active();
  if (!b || !b->initLibrary(nullptr)) {
    if (err) *err = b ? std::string(b->name) + " is not available" : "Frame generation is not available on this GPU";
    return false;
  }
  std::unique_ptr<FrameGenBackend> be = b->makeFrameGen();
  if (!be->Init(width, height, quality, stream, err)) return false;
  impl_->be = std::move(be);
  width_ = width;
  height_ = height;
  quality_ = quality;
  return true;
}

const GpuImage* FrameGen::Run(const GpuImage& prev, uint64_t prevId, const GpuImage& next, uint64_t nextId, float t,
                              bool shotChange) {
  return impl_->be ? impl_->be->Run(prev, prevId, next, nextId, t, shotChange) : nullptr;
}

// ------------------------------------------------------------------ Super resolution

#if !defined(VIDBOX_HAVE_NVVFX)
// The modes are NVIDIA's (vfx_nvidia.cpp); without it there are none.
const VsrModeInfo kVsrModes[] = {{0, "Unavailable", false}};
const int kVsrModeCount = 1;
#endif

struct SuperRes::Impl {
  std::unique_ptr<SuperResBackend> be;
};

SuperRes::SuperRes() : impl_(std::make_unique<Impl>()) {}
SuperRes::~SuperRes() { Shutdown(); }
bool SuperRes::Ready() const { return impl_->be != nullptr; }

void SuperRes::Shutdown() {
  impl_->be.reset();
  mode_ = -1;
}

bool SuperRes::Init(int inW, int inH, int outW, int outH, int mode, GpuStream stream, std::string* err) {
  Shutdown();
  const VfxBackend* b = Active();
  if (!b || !b->makeSuperRes || !b->initLibrary(nullptr)) {
    if (err) *err = "Super resolution is not available on this GPU";
    return false;
  }
  std::unique_ptr<SuperResBackend> be = b->makeSuperRes();
  if (!be->Init(inW, inH, outW, outH, mode, stream, err)) return false;
  impl_->be = std::move(be);
  inW_ = inW;
  inH_ = inH;
  reqW_ = outW;
  reqH_ = outH;
  outW_ = outW;
  outH_ = outH;
  mode_ = mode;
  return true;
}

bool SuperRes::Run(const GpuImage& in, GpuImage& out) { return impl_->be && impl_->be->Run(in, out); }
