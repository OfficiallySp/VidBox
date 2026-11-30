// vfx.h without a backend (Linux built without the NVIDIA Video Effects SDK): both features are unavailable.
#include "vfx.h"
#include "common.h"

static const std::string kEmpty;

bool VfxInitLibrary(std::string* sdkDirOut) {
  static bool logged = false;
  if (!logged) {
    logged = true;
    LogF("vfx: built without a frame generation / super resolution backend");
  }
  if (sdkDirOut) sdkDirOut->clear();
  return false;
}
const std::string& VfxSdkDir() { return kEmpty; }
const char* VfxBackendName() { return ""; }

struct FrameGen::Impl {};
FrameGen::FrameGen() : impl_(std::make_unique<Impl>()) {}
FrameGen::~FrameGen() = default;
bool FrameGen::Ready() const { return false; }
void FrameGen::Shutdown() {}
bool FrameGen::Init(int, int, int, GpuStream, std::string* err) {
  if (err) *err = "Frame generation is not available in this build";
  return false;
}
const GpuImage* FrameGen::Run(const GpuImage&, const GpuImage&, float, bool) { return nullptr; }

const VsrModeInfo kVsrModes[] = {{0, "Unavailable", false}};
const int kVsrModeCount = 1;

struct SuperRes::Impl {};
SuperRes::SuperRes() : impl_(std::make_unique<Impl>()) {}
SuperRes::~SuperRes() = default;
bool SuperRes::Ready() const { return false; }
void SuperRes::Shutdown() {}
bool SuperRes::Init(int, int, int, int, int, GpuStream, std::string* err) {
  if (err) *err = "Super resolution is not available in this build";
  return false;
}
bool SuperRes::Run(const GpuImage&, GpuImage&) { return false; }
