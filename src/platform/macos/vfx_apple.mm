// vfx.h on VideoToolbox frame processing (macOS), Apple's counterpart to NVIDIA's Video Effects:
//   Frame generation   VTLowLatencyFrameInterpolation (macOS 26) or VTFrameRateConversion (macOS 15.4), both
//                      synthesizing a frame at an arbitrary phase between two inputs (NVIDIA's "timestep" mode).
//   Super resolution   VTLowLatencySuperResolutionScaler (macOS 26), fixed scale factors.
//
// GpuImages are shared-memory MTLBuffers (gpu_metal.mm), so frames move in and out of the processor's
// IOSurface-backed pixel buffers with Accelerate on the CPU (well under a millisecond per 1080p frame).
#include "vfx.h"
#include "common.h"

#import <Accelerate/Accelerate.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <VideoToolbox/VideoToolbox.h>

#include <algorithm>
#include <cmath>

#if __has_include(<VideoToolbox/VTFrameProcessor.h>)
#import <VideoToolbox/VTFrameProcessor.h>
#define VB_HAVE_FRC 1
#endif
#if defined(VB_HAVE_FRC) && defined(__MAC_26_0) && __MAC_OS_X_VERSION_MAX_ALLOWED >= __MAC_26_0
#define VB_HAVE_LOW_LATENCY 1
#endif

static std::string g_name = "Apple VideoToolbox";
const std::string& VfxSdkDir() { return g_name; }
const char* VfxBackendName() { return "Apple VideoToolbox"; }
int VfxFrameGenFixedSteps() { return 0; }
bool VfxHasSuperRes() { return true; }  // on macOS 26 and later; before that SuperRes::Init says why not

bool VfxInitLibrary(std::string* sdkDirOut) {
  static int state = 0;
  if (state == 0) {
    state = 2;
#ifdef VB_HAVE_FRC
    if (@available(macOS 15.4, *)) {
      bool frc = VTFrameRateConversionConfiguration.isSupported;
      bool ll = false;
#ifdef VB_HAVE_LOW_LATENCY
      if (@available(macOS 26.0, *)) ll = VTLowLatencyFrameInterpolationConfiguration.isSupported;
#endif
      LogF("vfx: VideoToolbox frame rate conversion %s, low-latency interpolation %s", frc ? "yes" : "no",
           ll ? "yes" : "no");
      if (frc || ll) state = 1;
    } else {
      LogF("vfx: frame generation needs macOS 15.4 or later");
    }
#else
    LogF("vfx: built with an SDK older than macOS 15.4: no frame generation");
#endif
  }
  if (sdkDirOut) *sdkDirOut = state == 1 ? g_name : std::string();
  return state == 1;
}

#ifdef VB_HAVE_FRC

namespace {

// RGBA GpuImage <-> pixel buffer (BGRA or bi-planar 4:2:0).
struct Converter {
  OSType pf = kCVPixelFormatType_32BGRA;
  vImage_ARGBToYpCbCr toYuv{};
  vImage_YpCbCrToARGB toRgb{};

  bool Init(OSType format) {
    pf = format;
    if (pf == kCVPixelFormatType_32BGRA) return true;
    bool full = pf == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange;
    vImage_YpCbCrPixelRange range = full ? vImage_YpCbCrPixelRange{0, 128, 255, 255, 255, 1, 255, 0}
                                         : vImage_YpCbCrPixelRange{16, 128, 235, 240, 235, 16, 240, 16};
    return vImageConvert_ARGBToYpCbCr_GenerateConversion(kvImage_ARGBToYpCbCrMatrix_ITU_R_709_2, &range, &toYuv,
                                                         kvImageARGB8888, kvImage420Yp8_CbCr8,
                                                         kvImageNoFlags) == kvImageNoError &&
           vImageConvert_YpCbCrToARGB_GenerateConversion(kvImage_YpCbCrToARGBMatrix_ITU_R_709_2, &range, &toRgb,
                                                         kvImage420Yp8_CbCr8, kvImageARGB8888,
                                                         kvImageNoFlags) == kvImageNoError;
  }

  bool ToBuffer(const GpuImage& img, CVPixelBufferRef pb) {
    if (CVPixelBufferLockBaseAddress(pb, 0) != kCVReturnSuccess) return false;
    vImage_Buffer src{img.ptr, vImagePixelCount(img.height), vImagePixelCount(img.width), img.pitch};
    vImage_Error e;
    if (pf == kCVPixelFormatType_32BGRA) {
      vImage_Buffer dst{CVPixelBufferGetBaseAddress(pb), vImagePixelCount(img.height), vImagePixelCount(img.width),
                        CVPixelBufferGetBytesPerRow(pb)};
      const uint8_t map[4] = {2, 1, 0, 3};  // RGBA -> BGRA
      e = vImagePermuteChannels_ARGB8888(&src, &dst, map, kvImageNoFlags);
    } else {
      vImage_Buffer y{CVPixelBufferGetBaseAddressOfPlane(pb, 0), vImagePixelCount(img.height),
                      vImagePixelCount(img.width), CVPixelBufferGetBytesPerRowOfPlane(pb, 0)};
      vImage_Buffer c{CVPixelBufferGetBaseAddressOfPlane(pb, 1), vImagePixelCount((img.height + 1) / 2),
                      vImagePixelCount((img.width + 1) / 2), CVPixelBufferGetBytesPerRowOfPlane(pb, 1)};
      const uint8_t map[4] = {3, 0, 1, 2};  // RGBA read as ARGB
      e = vImageConvert_ARGB8888To420Yp8_CbCr8(&src, &y, &c, &toYuv, map, kvImageNoFlags);
    }
    CVPixelBufferUnlockBaseAddress(pb, 0);
    return e == kvImageNoError;
  }

  bool FromBuffer(CVPixelBufferRef pb, GpuImage& img) {
    if (CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess) return false;
    vImage_Buffer dst{img.ptr, vImagePixelCount(img.height), vImagePixelCount(img.width), img.pitch};
    vImage_Error e;
    if (pf == kCVPixelFormatType_32BGRA) {
      vImage_Buffer src{CVPixelBufferGetBaseAddress(pb), vImagePixelCount(img.height), vImagePixelCount(img.width),
                        CVPixelBufferGetBytesPerRow(pb)};
      const uint8_t map[4] = {2, 1, 0, 3};  // BGRA -> RGBA
      e = vImagePermuteChannels_ARGB8888(&src, &dst, map, kvImageNoFlags);
    } else {
      vImage_Buffer y{CVPixelBufferGetBaseAddressOfPlane(pb, 0), vImagePixelCount(img.height),
                      vImagePixelCount(img.width), CVPixelBufferGetBytesPerRowOfPlane(pb, 0)};
      vImage_Buffer c{CVPixelBufferGetBaseAddressOfPlane(pb, 1), vImagePixelCount((img.height + 1) / 2),
                      vImagePixelCount((img.width + 1) / 2), CVPixelBufferGetBytesPerRowOfPlane(pb, 1)};
      const uint8_t map[4] = {1, 2, 3, 0};  // ARGB -> RGBA
      e = vImageConvert_420Yp8_CbCr8ToARGB8888(&y, &c, &dst, &toRgb, map, 255, kvImageNoFlags);
    }
    CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
    return e == kvImageNoError;
  }
};

// The best pixel format a configuration accepts.
OSType PickFormat(NSArray<NSNumber*>* supported) {
  OSType prefs[] = {kCVPixelFormatType_32BGRA, kCVPixelFormatType_420YpCbCr8BiPlanarFullRange,
                    kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange};
  for (OSType p : prefs)
    for (NSNumber* n in supported)
      if (OSType(n.unsignedIntValue) == p) return p;
  return 0;
}

CVPixelBufferPoolRef MakePool(NSDictionary* attrs, OSType pf, int w, int h) {
  NSMutableDictionary* a = attrs ? [attrs mutableCopy] : [NSMutableDictionary new];
  a[(id)kCVPixelBufferPixelFormatTypeKey] = @(pf);
  a[(id)kCVPixelBufferWidthKey] = @(w);
  a[(id)kCVPixelBufferHeightKey] = @(h);
  if (!a[(id)kCVPixelBufferIOSurfacePropertiesKey]) a[(id)kCVPixelBufferIOSurfacePropertiesKey] = @{};
  CVPixelBufferPoolRef pool = nullptr;
  CVPixelBufferPoolCreate(nullptr, nullptr, (__bridge CFDictionaryRef)a, &pool);
  return pool;
}

CVPixelBufferRef FromPool(CVPixelBufferPoolRef pool) {
  CVPixelBufferRef pb = nullptr;
  CVPixelBufferPoolCreatePixelBuffer(nullptr, pool, &pb);
  return pb;
}

std::string ErrText(NSError* e) { return e ? e.localizedDescription.UTF8String : "unknown error"; }

}  // namespace

// ------------------------------------------------------------------ Frame generation

struct FrameGen::Impl {
  id processor = nil;  // VTFrameProcessor
  bool lowLatency = false;
  CVPixelBufferPoolRef srcPool = nullptr, dstPool = nullptr;
  Converter conv;
  GpuImage out;
  int64_t pts = 0;
  int failures = 0;

  void Release() {
    if (processor) {
      if (@available(macOS 15.4, *)) [(VTFrameProcessor*)processor endSession];
    }
    processor = nil;
    if (srcPool) CVPixelBufferPoolRelease(srcPool);
    if (dstPool) CVPixelBufferPoolRelease(dstPool);
    srcPool = dstPool = nullptr;
    out.Free();
  }
};

FrameGen::FrameGen() : impl_(std::make_unique<Impl>()) {}
FrameGen::~FrameGen() { Shutdown(); }
bool FrameGen::Ready() const { return impl_->processor != nil; }

void FrameGen::Shutdown() {
  impl_->Release();
  width_ = height_ = 0;
  quality_ = -1;
}

bool FrameGen::Init(int width, int height, int quality, GpuStream, std::string* err) {
  Shutdown();
  if (!VfxInitLibrary(nullptr)) { if (err) *err = "Frame generation needs macOS 15.4 or later"; return false; }
  Impl& m = *impl_;
  if (@available(macOS 15.4, *)) {
    @autoreleasepool {
      id config = nil;
      NSArray<NSNumber*>* formats = nil;
      NSDictionary *srcAttrs = nil, *dstAttrs = nil;
#ifdef VB_HAVE_LOW_LATENCY
      // Low latency is what a live picture needs; the regular converter is the fallback (and "High" quality).
      if (@available(macOS 26.0, *)) {
        if (quality < 2 && VTLowLatencyFrameInterpolationConfiguration.isSupported) {
          VTLowLatencyFrameInterpolationConfiguration* c =
              [[VTLowLatencyFrameInterpolationConfiguration alloc] initWithFrameWidth:width
                                                                          frameHeight:height
                                                           numberOfInterpolatedFrames:1];
          if (c) {
            config = c;
            formats = c.frameSupportedPixelFormats;
            srcAttrs = c.sourcePixelBufferAttributes;
            dstAttrs = c.destinationPixelBufferAttributes;
            m.lowLatency = true;
          }
        }
      }
#endif
      if (!config) {
        auto q = quality >= 2 ? VTFrameRateConversionConfigurationQualityPrioritizationQuality
                              : VTFrameRateConversionConfigurationQualityPrioritizationNormal;
        VTFrameRateConversionConfiguration* c =
            [[VTFrameRateConversionConfiguration alloc] initWithFrameWidth:width
                                                               frameHeight:height
                                                        usePrecomputedFlow:NO
                                                     qualityPrioritization:q
                                                                  revision:VTFrameRateConversionConfigurationRevision1];
        if (!c) { if (err) *err = "VideoToolbox can't convert frames of this size"; return false; }
        config = c;
        formats = c.frameSupportedPixelFormats;
        srcAttrs = c.sourcePixelBufferAttributes;
        dstAttrs = c.destinationPixelBufferAttributes;
        m.lowLatency = false;
      }
      OSType pf = PickFormat(formats);
      if (!pf || !m.conv.Init(pf)) { if (err) *err = "No usable pixel format for frame generation"; return false; }
      m.srcPool = MakePool(srcAttrs, pf, width, height);
      m.dstPool = MakePool(dstAttrs, pf, width, height);
      if (!m.srcPool || !m.dstPool) { if (err) *err = "Could not allocate frame buffers"; Shutdown(); return false; }
      VTFrameProcessor* proc = [VTFrameProcessor new];
      NSError* e = nil;
      double t0 = NowSec();
      if (![proc startSessionWithConfiguration:config error:&e]) {
        if (err) *err = "Starting frame generation failed: " + ErrText(e);
        Shutdown();
        return false;
      }
      m.processor = proc;
      if (!m.out.Alloc(width, height)) { if (err) *err = "Out of memory"; Shutdown(); return false; }
      LogF("vfx: VideoToolbox %s %dx%d started in %.0f ms", m.lowLatency ? "low-latency interpolation" : "frame rate conversion",
           width, height, (NowSec() - t0) * 1000);
    }
  } else {
    if (err) *err = "Frame generation needs macOS 15.4 or later";
    return false;
  }
  width_ = width;
  height_ = height;
  quality_ = quality;
  m.failures = 0;
  return true;
}

const GpuImage* FrameGen::Run(const GpuImage& prev, uint64_t, const GpuImage& next, uint64_t, float t, bool) {
  Impl& m = *impl_;
  if (!m.processor) return nullptr;
  const GpuImage* result = nullptr;
  if (@available(macOS 15.4, *)) {
    @autoreleasepool {
      CVPixelBufferRef a = FromPool(m.srcPool), b = FromPool(m.srcPool), d = FromPool(m.dstPool);
      if (a && b && d && m.conv.ToBuffer(prev, a) && m.conv.ToBuffer(next, b)) {
        int64_t base = m.pts;
        m.pts += 2;
        VTFrameProcessorFrame* fa = [[VTFrameProcessorFrame alloc] initWithBuffer:a presentationTimeStamp:CMTimeMake(base, 600)];
        VTFrameProcessorFrame* fb = [[VTFrameProcessorFrame alloc] initWithBuffer:b presentationTimeStamp:CMTimeMake(base + 2, 600)];
        VTFrameProcessorFrame* fd = [[VTFrameProcessorFrame alloc] initWithBuffer:d presentationTimeStamp:CMTimeMake(base + 1, 600)];
        NSArray<NSNumber*>* phase = @[ @(t) ];
        id params = nil;
#ifdef VB_HAVE_LOW_LATENCY
        if (m.lowLatency) {
          if (@available(macOS 26.0, *)) {
            params = [[VTLowLatencyFrameInterpolationParameters alloc] initWithSourceFrame:fb
                                                                             previousFrame:fa
                                                                        interpolationPhase:phase
                                                                         destinationFrames:@[ fd ]];
          }
        }
#endif
        if (!params) {
          params = [[VTFrameRateConversionParameters alloc] initWithSourceFrame:fa
                                                                      nextFrame:fb
                                                                    opticalFlow:nil
                                                             interpolationPhase:phase
                                                                 submissionMode:VTFrameRateConversionParametersSubmissionModeRandom
                                                              destinationFrames:@[ fd ]];
        }
        NSError* e = nil;
        if (params && [(VTFrameProcessor*)m.processor processWithParameters:params error:&e]) {
          if (m.conv.FromBuffer(d, m.out)) result = &m.out;
        } else if (m.failures++ < 5) {
          LogF("vfx: frame generation failed: %s", ErrText(e).c_str());
        }
      }
      if (a) CVPixelBufferRelease(a);
      if (b) CVPixelBufferRelease(b);
      if (d) CVPixelBufferRelease(d);
    }
  }
  return result;
}

// ------------------------------------------------------------------ Super resolution

const VsrModeInfo kVsrModes[] = {{0, "Apple super resolution (macOS 26)", false}};
const int kVsrModeCount = 1;

struct SuperRes::Impl {
  id processor = nil;
  CVPixelBufferPoolRef srcPool = nullptr, dstPool = nullptr;
  Converter conv;
  int64_t pts = 0;
  int failures = 0;

  void Release() {
    if (processor) {
      if (@available(macOS 15.4, *)) [(VTFrameProcessor*)processor endSession];
    }
    processor = nil;
    if (srcPool) CVPixelBufferPoolRelease(srcPool);
    if (dstPool) CVPixelBufferPoolRelease(dstPool);
    srcPool = dstPool = nullptr;
  }
};

SuperRes::SuperRes() : impl_(std::make_unique<Impl>()) {}
SuperRes::~SuperRes() { Shutdown(); }
bool SuperRes::Ready() const { return impl_->processor != nil; }

void SuperRes::Shutdown() {
  impl_->Release();
  mode_ = -1;
}

bool SuperRes::Init(int inW, int inH, int outW, int outH, int mode, GpuStream, std::string* err) {
  Shutdown();
#ifdef VB_HAVE_LOW_LATENCY
  if (@available(macOS 26.0, *)) {
    @autoreleasepool {
      Impl& m = *impl_;
      if (!VTLowLatencySuperResolutionScalerConfiguration.isSupported) {
        if (err) *err = "Super resolution is not supported on this Mac";
        return false;
      }
      // The smallest supported factor that reaches the requested height, else the largest there is.
      NSArray<NSNumber*>* factors =
          [VTLowLatencySuperResolutionScalerConfiguration supportedScaleFactorsForFrameWidth:inW frameHeight:inH];
      double want = double(outH) / std::max(1, inH);
      float factor = 0;
      for (NSNumber* f in factors) {
        float v = f.floatValue;
        if (v >= want - 0.01 && (factor == 0 || v < factor)) factor = v;
      }
      if (factor == 0)
        for (NSNumber* f in factors) factor = std::max(factor, f.floatValue);
      if (factor <= 1.0f) { if (err) *err = "No super resolution scale factor for this size"; return false; }
      VTLowLatencySuperResolutionScalerConfiguration* c =
          [[VTLowLatencySuperResolutionScalerConfiguration alloc] initWithFrameWidth:inW frameHeight:inH scaleFactor:factor];
      if (!c) { if (err) *err = "VideoToolbox can't upscale frames of this size"; return false; }
      int ow = int(std::lround(inW * factor)), oh = int(std::lround(inH * factor));
      OSType pf = PickFormat(c.frameSupportedPixelFormats);
      if (!pf || !m.conv.Init(pf)) { if (err) *err = "No usable pixel format for super resolution"; return false; }
      m.srcPool = MakePool(c.sourcePixelBufferAttributes, pf, inW, inH);
      m.dstPool = MakePool(c.destinationPixelBufferAttributes, pf, ow, oh);
      if (!m.srcPool || !m.dstPool) { if (err) *err = "Could not allocate frame buffers"; Shutdown(); return false; }
      VTFrameProcessor* proc = [VTFrameProcessor new];
      NSError* e = nil;
      if (![proc startSessionWithConfiguration:c error:&e]) {
        if (err) *err = "Starting super resolution failed: " + ErrText(e);
        Shutdown();
        return false;
      }
      m.processor = proc;
      inW_ = inW; inH_ = inH; reqW_ = outW; reqH_ = outH; outW_ = ow; outH_ = oh; mode_ = mode;
      LogF("vfx: VideoToolbox super resolution %dx%d -> %dx%d (x%.2f)", inW, inH, ow, oh, factor);
      return true;
    }
  }
#endif
  (void)inW; (void)inH; (void)outW; (void)outH; (void)mode;
  if (err) *err = "Super resolution needs macOS 26 or later";
  return false;
}

bool SuperRes::Run(const GpuImage& in, GpuImage& out) {
#ifdef VB_HAVE_LOW_LATENCY
  Impl& m = *impl_;
  if (!m.processor) return false;
  bool ok = false;
  if (@available(macOS 26.0, *)) {
    @autoreleasepool {
      CVPixelBufferRef s = FromPool(m.srcPool), d = FromPool(m.dstPool);
      if (s && d && m.conv.ToBuffer(in, s)) {
        int64_t t = m.pts++;
        VTFrameProcessorFrame* fs = [[VTFrameProcessorFrame alloc] initWithBuffer:s presentationTimeStamp:CMTimeMake(t, 600)];
        VTFrameProcessorFrame* fd = [[VTFrameProcessorFrame alloc] initWithBuffer:d presentationTimeStamp:CMTimeMake(t, 600)];
        VTLowLatencySuperResolutionScalerParameters* p =
            [[VTLowLatencySuperResolutionScalerParameters alloc] initWithSourceFrame:fs destinationFrame:fd];
        NSError* e = nil;
        if (p && [(VTFrameProcessor*)m.processor processWithParameters:p error:&e]) ok = m.conv.FromBuffer(d, out);
        else if (m.failures++ < 5) LogF("vfx: super resolution failed: %s", ErrText(e).c_str());
      }
      if (s) CVPixelBufferRelease(s);
      if (d) CVPixelBufferRelease(d);
    }
  }
  return ok;
#else
  (void)in; (void)out;
  return false;
#endif
}

#else  // SDK without VTFrameProcessor

struct FrameGen::Impl {};
FrameGen::FrameGen() : impl_(std::make_unique<Impl>()) {}
FrameGen::~FrameGen() = default;
bool FrameGen::Ready() const { return false; }
void FrameGen::Shutdown() {}
bool FrameGen::Init(int, int, int, GpuStream, std::string* err) {
  if (err) *err = "This build has no frame generation (macOS SDK older than 15.4)";
  return false;
}
const GpuImage* FrameGen::Run(const GpuImage&, uint64_t, const GpuImage&, uint64_t, float, bool) { return nullptr; }

const VsrModeInfo kVsrModes[] = {{0, "Unavailable", false}};
const int kVsrModeCount = 1;

struct SuperRes::Impl {};
SuperRes::SuperRes() : impl_(std::make_unique<Impl>()) {}
SuperRes::~SuperRes() = default;
bool SuperRes::Ready() const { return false; }
void SuperRes::Shutdown() {}
bool SuperRes::Init(int, int, int, int, int, GpuStream, std::string* err) {
  if (err) *err = "This build has no super resolution";
  return false;
}
bool SuperRes::Run(const GpuImage&, GpuImage&) { return false; }

#endif
