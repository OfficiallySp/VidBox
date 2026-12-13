// The vfx.h backend on the NVIDIA Video Effects SDK (Video Frame Generation, Video Super Resolution), for the CUDA
// path (vfx_backend.h).
//   Windows: the SDK's proxy sources load NVVideoEffects.dll at run time from <exe>\vfx\bin (or the checkout's SDK
//            in dev builds).
//   Linux:   linked against the Linux SDK's libraries (VIDBOX_NVVFX_DIR), found at run time through the RPATH
//            <exe>/vfx/lib.
#include "vfx_backend.h"
#include "common.h"

#ifdef _WIN32
#include <windows.h>
#endif

#include <filesystem>

#include "nvVideoEffects.h"
#include "nvCVStatus.h"
#include "nvVFXVideoFrameGeneration.h"
#include "nvVFXVideoSuperRes.h"

#ifdef _WIN32
// Used by the SDK's nvVideoEffectsProxy.cpp to locate NVVideoEffects.dll.
char* g_nvVFXSDKPath = nullptr;
#endif

namespace {

std::string g_sdkDir;
std::string g_binDir;
std::string g_modelDir;

const std::string& NvSdkDir() { return g_sdkDir; }

std::string VfxStatusString(NvCV_Status status) {
  const char* s = NvCV_GetErrorStringFromCode(status);
  return std::string(s ? s : "unknown") + " (" + std::to_string(int(status)) + ")";
}

bool NvInitLibrary(std::string* sdkDirOut) {
  static int state = 0;  // 0 untried, 1 ok, 2 failed
  if (state == 0) {
    namespace fs = std::filesystem;
    std::error_code ec;
#ifdef _WIN32
    const char* kLib = "NVVideoEffects.dll";
    const char* kLibDir = "bin";
#else
    const char* kLib = "libVideoFX.so";
    const char* kLibDir = "lib";
#endif
    // Prefer a copy shipped next to the app (vfx/), else the SDK the app was built against.
    std::string candidates[] = {PathUtf8(ExeDir() / "vfx"), VIDBOX_VFX_SDK_DIR};
    for (auto& c : candidates) {
      if (c.empty()) continue;  // release builds have no SDK fallback
      fs::path bin = PathFromUtf8(c) / kLibDir;
      if (fs::exists(bin / kLib, ec)) {
        g_sdkDir = c;
        g_binDir = PathUtf8(bin);
        g_modelDir = PathUtf8(PathFromUtf8(c) / "bin" / "models");
        if (!fs::exists(PathFromUtf8(g_modelDir), ec)) g_modelDir = PathUtf8(bin / "models");
        break;
      }
    }
    if (g_binDir.empty()) {
      LogF("vfx: NVIDIA Video Effects SDK not found");
      state = 2;
    } else {
#ifdef _WIN32
      for (auto& ch : g_binDir) if (ch == '/') ch = '\\';
      g_nvVFXSDKPath = g_binDir.data();
      SetDllDirectoryA(g_binDir.c_str());
#endif
      unsigned int ver = 0;
      NvCV_Status s = NvVFX_GetVersion(&ver);
      if (s == NVCV_SUCCESS) {
        LogF("vfx: SDK %u.%u.%u at %s", ver >> 24, (ver >> 16) & 255, (ver >> 8) & 255, g_sdkDir.c_str());
        NvVFX_ConfigureLogger(NVCV_LOG_WARNING, PathUtf8(AppDataDir() / "nvvfx.log").c_str(), nullptr, nullptr);
        state = 1;
      } else {
#ifdef _WIN32
        HMODULE h = LoadLibraryExA((g_binDir + "\\NVVideoEffects.dll").c_str(), nullptr,
                                   LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
        LogF("vfx: failed to load NVVideoEffects.dll (%d), direct load %s, GetLastError %lu", int(s),
             h ? "ok" : "failed", GetLastError());
#else
        LogF("vfx: failed to initialize the Video Effects SDK (%d)", int(s));
#endif
        state = 2;
      }
    }
  }
  if (sdkDirOut) *sdkDirOut = g_sdkDir;
  return state == 1;
}

NvCVImage Wrap(const GpuImage& g) {
  NvCVImage im{};
  NvCVImage_Init(&im, unsigned(g.width), unsigned(g.height), int(g.pitch), g.ptr, NVCV_RGBA, NVCV_U8, NVCV_CHUNKY,
                 NVCV_GPU);
  return im;
}

#define VFX_CHECK(call, what)                                         \
  do {                                                                \
    NvCV_Status _s = (call);                                          \
    if (_s != NVCV_SUCCESS) {                                         \
      if (err) *err = std::string(what) + ": " + VfxStatusString(_s); \
      LogF("vfx: %s failed: %s", what, VfxStatusString(_s).c_str()); \
      Shutdown();                                                     \
      return false;                                                   \
    }                                                                 \
  } while (0)

// ------------------------------------------------------------------ Frame generation

class NvFrameGen : public FrameGenBackend {
 public:
  ~NvFrameGen() override { Shutdown(); }
  bool Init(int width, int height, int quality, GpuStream stream, std::string* err) override;
  bool Ready() const override { return fx != nullptr; }
  const GpuImage* Run(const GpuImage& prev, uint64_t, const GpuImage& next, uint64_t, float t,
                      bool shotChange) override;

 private:
  void Shutdown();

  NvVFX_Handle fx = nullptr;
  GpuImage out;
  // VFG keeps pointers to these descriptors, so they must outlive every Run.
  NvCVImage in0{}, in1{}, outIm{};
  int failures = 0;
};

void NvFrameGen::Shutdown() {
  if (fx) NvVFX_DestroyEffect(fx);
  fx = nullptr;
  out.Free();
}

bool NvFrameGen::Init(int width, int height, int quality, GpuStream stream, std::string* err) {
  Shutdown();
  VFX_CHECK(NvVFX_CreateEffect(NVVFX_FX_VIDEO_FRAME_GENERATION, &fx), "Create frame generation");
  NvVFX_SetString(fx, NVVFX_MODEL_DIRECTORY, g_modelDir.c_str());
  VFX_CHECK(NvVFX_SetCudaStream(fx, NVVFX_CUDA_STREAM, stream), "Set stream");
  VFX_CHECK(NvVFX_SetU32(fx, NVVFX_INPUT_WIDTH, unsigned(width)), "Set width");
  VFX_CHECK(NvVFX_SetU32(fx, NVVFX_INPUT_HEIGHT, unsigned(height)), "Set height");
  VFX_CHECK(NvVFX_SetU32(fx, NVVFXVIDEOFRAMEGENERATION_MODE, unsigned(quality)), "Set quality");
  NvVFX_SetU32(fx, NVVFXVIDEOFRAMEGENERATION_AUTOMATIC_SHOT_CHANGE_DETECTION_ENABLED, 1u);
  double t0 = NowSec();
  VFX_CHECK(NvVFX_Load(fx), "Load frame generation model");

  // Same order as NVIDIA's sample: output image and timestep mode are set after Load.
  if (!out.Alloc(width, height)) { if (err) *err = "Out of GPU memory"; Shutdown(); return false; }
  outIm = Wrap(out);
  VFX_CHECK(NvVFX_SetImage(fx, NVVFX_OUTPUT_IMAGE, &outIm), "Set output");
  // Timestep mode: we pick the exact instant to synthesize for each display refresh.
  VFX_CHECK(NvVFX_SetU32(fx, NVVFXVIDEOFRAMEGENERATION_FRAME_MULTIPLIER, 0u), "Set timestep mode");
  LogF("vfx: frame generation %dx%d quality %d loaded in %.0f ms", width, height, quality, (NowSec() - t0) * 1000);
  failures = 0;
  return true;
}

const GpuImage* NvFrameGen::Run(const GpuImage& prev, uint64_t, const GpuImage& next, uint64_t, float t,
                                bool shotChange) {
  if (!fx) return nullptr;
  in0 = Wrap(prev);
  in1 = Wrap(next);
  NvVFX_SetImage(fx, NVVFX_INPUT_IMAGE_0, &in0);
  NvVFX_SetImage(fx, NVVFX_INPUT_IMAGE_1, &in1);
  NvVFX_SetU32(fx, NVVFXVIDEOFRAMEGENERATION_SHOT_CHANGE, shotChange ? 1u : 0u);
  NvVFX_SetF32(fx, NVVFXVIDEOFRAMEGENERATION_TIMESTEP, t);
  NvCV_Status s = NvVFX_Run(fx, 1);
  if (s != NVCV_SUCCESS) {
    if (failures++ < 5) LogF("vfx: frame generation run failed: %s", VfxStatusString(s).c_str());
    return nullptr;
  }
  return &out;
}

}  // namespace

// ------------------------------------------------------------------ Super resolution

const VsrModeInfo kVsrModes[] = {
  {0, "Bicubic (no AI)", false},
  {1, "Low", false},
  {2, "Medium", false},
  {3, "High", false},
  {4, "Ultra", false},
  {16, "High bitrate - Low", false},
  {17, "High bitrate - Medium", false},
  {18, "High bitrate - High", false},
  {19, "High bitrate - Ultra", false},
  {21, "Streaming artifacts - Medium", false},
  {23, "Streaming artifacts - Ultra", false},
  {8, "Denoise only - Low", true},
  {9, "Denoise only - Medium", true},
  {10, "Denoise only - High", true},
  {11, "Denoise only - Ultra", true},
  {12, "Deblur only - Low", true},
  {13, "Deblur only - Medium", true},
  {14, "Deblur only - High", true},
  {15, "Deblur only - Ultra", true},
};
const int kVsrModeCount = int(sizeof(kVsrModes) / sizeof(kVsrModes[0]));

namespace {

class NvSuperRes : public SuperResBackend {
 public:
  ~NvSuperRes() override { Shutdown(); }
  bool Init(int inW, int inH, int outW, int outH, int mode, GpuStream stream, std::string* err) override;
  bool Run(const GpuImage& in, GpuImage& out) override;

 private:
  void Shutdown() {
    if (fx) NvVFX_DestroyEffect(fx);
    fx = nullptr;
  }

  NvVFX_Handle fx = nullptr;
  NvCVImage inIm{}, outIm{};
  int failures = 0;
};

bool NvSuperRes::Init(int inW, int inH, int outW, int outH, int mode, GpuStream stream, std::string* err) {
  Shutdown();
  VFX_CHECK(NvVFX_CreateEffect(NVVFX_FX_VIDEO_SUPER_RES, &fx), "Create super resolution");
  NvVFX_SetString(fx, NVVFX_MODEL_DIRECTORY, g_modelDir.c_str());
  VFX_CHECK(NvVFX_SetCudaStream(fx, NVVFX_CUDA_STREAM, stream), "Set stream");
  NvVFX_SetU32(fx, NVVFX_IMAGE_ENCODING_MODE, NVVFX_IMAGE_ENCODING_RGB8);
  NvCV_Status s = NvVFX_SetU32(fx, NVVFX_QUALITY_LEVEL, unsigned(mode));
  if (s == NVCV_ERR_SELECTOR) s = NvVFX_SetU32(fx, NVVFX_MODE, unsigned(mode));
  VFX_CHECK(s, "Set super resolution mode");
  // Placeholder images with the right geometry so Load can size its buffers.
  GpuImage tmpIn, tmpOut;
  if (!tmpIn.Alloc(inW, inH) || !tmpOut.Alloc(outW, outH)) {
    if (err) *err = "Out of GPU memory";
    Shutdown();
    return false;
  }
  NvCVImage i = Wrap(tmpIn), o = Wrap(tmpOut);
  NvVFX_SetImage(fx, NVVFX_INPUT_IMAGE, &i);
  NvVFX_SetImage(fx, NVVFX_OUTPUT_IMAGE, &o);
  NvCV_Status ls = NvVFX_Load(fx);
  tmpIn.Free();
  tmpOut.Free();
  VFX_CHECK(ls, "Load super resolution");
  LogF("vfx: super resolution %dx%d -> %dx%d mode %d", inW, inH, outW, outH, mode);
  return true;
}

bool NvSuperRes::Run(const GpuImage& in, GpuImage& out) {
  if (!fx) return false;
  inIm = Wrap(in);
  outIm = Wrap(out);
  NvVFX_SetImage(fx, NVVFX_INPUT_IMAGE, &inIm);
  NvVFX_SetImage(fx, NVVFX_OUTPUT_IMAGE, &outIm);
  NvCV_Status s = NvVFX_Run(fx, 1);
  if (s != NVCV_SUCCESS) {
    if (failures++ < 5) LogF("vfx: super resolution run failed: %s", VfxStatusString(s).c_str());
    return false;
  }
  return true;
}

}  // namespace

const VfxBackend kNvidiaVfx = {
    "NVIDIA Video Effects",
    NvInitLibrary,
    NvSdkDir,
    0,
    []() -> std::unique_ptr<FrameGenBackend> { return std::make_unique<NvFrameGen>(); },
    []() -> std::unique_ptr<SuperResBackend> { return std::make_unique<NvSuperRes>(); },
};
