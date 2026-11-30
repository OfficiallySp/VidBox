// capture.h on AVFoundation (macOS): an AVCaptureSession with a video data output.
//
// Formats VidBox converts on the GPU are delivered as they are ('420v'/'420f' NV12, 'yuvs' YUY2, '2vuy' UYVY,
// 'BGRA'); anything else (MJPEG, H.264 cards) is converted by macOS to NV12. Frames arrive on a serial dispatch
// queue, one at a time.
#include "capture.h"
#include "common.h"

#import <AVFoundation/AVFoundation.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

using namespace capture_util;

namespace {

std::string FourCCString(FourCharCode c) {
  char s[5] = {char((c >> 24) & 255), char((c >> 16) & 255), char((c >> 8) & 255), char(c & 255), 0};
  for (int i = 0; i < 4; ++i) if (s[i] < 32 || s[i] > 126) s[i] = '?';
  return s;
}

std::string SubtypeName(FourCharCode c) {
  switch (c) {
    case kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange:
    case kCVPixelFormatType_420YpCbCr8BiPlanarFullRange: return "NV12";
    case kCVPixelFormatType_422YpCbCr8_yuvs: return "YUY2";
    case kCVPixelFormatType_422YpCbCr8: return "UYVY";
    case kCVPixelFormatType_32BGRA: return "RGB32";
    case 'dmb1': return "MJPEG";  // decoded by macOS
  }
  return FourCCString(c);
}

bool Delivered(FourCharCode c) {
  return c == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange || c == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange ||
         c == kCVPixelFormatType_422YpCbCr8_yuvs || c == kCVPixelFormatType_422YpCbCr8 || c == kCVPixelFormatType_32BGRA;
}

NSArray<AVCaptureDevice*>* VideoDevices() {
  NSArray<AVCaptureDeviceType>* types;
  if (@available(macOS 14.0, *)) {
    types = @[ AVCaptureDeviceTypeExternal, AVCaptureDeviceTypeBuiltInWideAngleCamera ];
  } else {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    types = @[ AVCaptureDeviceTypeExternalUnknown, AVCaptureDeviceTypeBuiltInWideAngleCamera ];
#pragma clang diagnostic pop
  }
  AVCaptureDeviceDiscoverySession* ds =
      [AVCaptureDeviceDiscoverySession discoverySessionWithDeviceTypes:types
                                                             mediaType:AVMediaTypeVideo
                                                              position:AVCaptureDevicePositionUnspecified];
  return ds.devices;
}

// Formats, de-duplicated and limited to standard rates; `tags` receives the index into device.formats.
void EnumFormats(AVCaptureDevice* dev, std::vector<CaptureFormat>& out, std::vector<unsigned>* tags) {
  std::vector<unsigned> tmp;
  if (!tags) tags = &tmp;
  NSArray<AVCaptureDeviceFormat*>* formats = dev.formats;
  for (NSUInteger i = 0; i < formats.count; ++i) {
    AVCaptureDeviceFormat* f = formats[i];
    CMFormatDescriptionRef d = f.formatDescription;
    FourCharCode st = CMFormatDescriptionGetMediaSubType(d);
    CMVideoDimensions dim = CMVideoFormatDescriptionGetDimensions(d);
    if (dim.width <= 0 || dim.height <= 0) continue;
    for (AVFrameRateRange* r in f.videoSupportedFrameRateRanges) {
      // The range's top rate exactly, plus the standard rates inside it.
      std::vector<std::pair<unsigned, unsigned>> rates;
      CMTime minDur = r.minFrameDuration;
      if (minDur.value > 0) rates.push_back({unsigned(minDur.timescale), unsigned(minDur.value)});
      for (int rate : {24, 25, 30, 50, 60, 120}) {
        if (rate >= r.minFrameRate - 0.01 && rate <= r.maxFrameRate + 0.01) rates.push_back({unsigned(rate), 1u});
      }
      for (auto& [num, den] : rates) {
        CaptureFormat cf;
        cf.subtype = SubtypeName(st);
        cf.width = dim.width;
        cf.height = dim.height;
        cf.fpsNum = num;
        cf.fpsDen = den;
        bool dup = false;
        for (auto& o : out) if (o.Same(cf)) { dup = true; break; }
        if (dup) continue;
        out.push_back(cf);
        tags->push_back(unsigned(i));
      }
    }
  }
  FilterRates(out, tags);
}

bool WaitForAccess(AVMediaType type) {
  AVAuthorizationStatus st = [AVCaptureDevice authorizationStatusForMediaType:type];
  if (st == AVAuthorizationStatusAuthorized) return true;
  if (st != AVAuthorizationStatusNotDetermined) return false;
  dispatch_semaphore_t sem = dispatch_semaphore_create(0);
  __block BOOL granted = NO;
  [AVCaptureDevice requestAccessForMediaType:type
                           completionHandler:^(BOOL ok) {
                             granted = ok;
                             dispatch_semaphore_signal(sem);
                           }];
  dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, int64_t(120) * NSEC_PER_SEC));
  return granted;
}

}  // namespace

bool MacRequestMicrophoneAccess() { return WaitForAccess(AVMediaTypeAudio); }

// ------------------------------------------------------------------ state

struct CaptureBridge;

@interface VBCaptureDelegate : NSObject <AVCaptureVideoDataOutputSampleBufferDelegate>
- (instancetype)initWithBridge:(std::shared_ptr<CaptureBridge>)bridge;
@end

struct CaptureClient::Impl {
  std::atomic<bool> running{false};
  std::thread openThread;
  FrameCallback onFrame;
  ResetCallback onReset;
  StatusTracker status;
  ClockMapper clock;
  std::vector<uint8_t> stage;  // contiguous copy of planes that aren't

  std::shared_ptr<CaptureBridge> bridge;
  AVCaptureSession* session = nil;
  AVCaptureVideoDataOutput* output = nil;
  VBCaptureDelegate* delegate = nil;
  dispatch_queue_t queue = nil;
  id observerError = nil, observerGone = nil;

  void Open(CaptureDevice dev, CaptureFormat want);
  void OnFrame(CMSampleBufferRef sb);
};

// The delegate's link to the client; cleared on Stop so late frames are dropped.
struct CaptureBridge {
  std::mutex mu;
  CaptureClient::Impl* impl = nullptr;
};

@implementation VBCaptureDelegate {
  std::shared_ptr<CaptureBridge> _bridge;
}
- (instancetype)initWithBridge:(std::shared_ptr<CaptureBridge>)bridge {
  if ((self = [super init])) _bridge = std::move(bridge);
  return self;
}
- (void)captureOutput:(AVCaptureOutput*)output
    didOutputSampleBuffer:(CMSampleBufferRef)sampleBuffer
           fromConnection:(AVCaptureConnection*)connection {
  std::lock_guard<std::mutex> l(_bridge->mu);
  if (_bridge->impl) _bridge->impl->OnFrame(sampleBuffer);
}
@end

std::vector<CaptureDevice> CaptureClient::ListDevices() {
  std::vector<CaptureDevice> out;
  @autoreleasepool {
    for (AVCaptureDevice* d in VideoDevices()) out.push_back({d.localizedName.UTF8String, d.uniqueID.UTF8String});
  }
  return out;
}

std::vector<CaptureFormat> CaptureClient::ListFormats(const std::string& link, std::string* err) {
  std::vector<CaptureFormat> out;
  @autoreleasepool {
    AVCaptureDevice* dev = [AVCaptureDevice deviceWithUniqueID:[NSString stringWithUTF8String:link.c_str()]];
    if (!dev) { if (err) *err = "The capture card was disconnected."; return out; }
    EnumFormats(dev, out, nullptr);
  }
  return out;
}

CaptureClient::CaptureClient() : impl_(std::make_unique<Impl>()) {}
CaptureClient::~CaptureClient() { Stop(); }
bool CaptureClient::Running() const { return impl_->running; }
CaptureStatus CaptureClient::Status() { return impl_->status.Get(); }

void CaptureClient::Start(const CaptureDevice& dev, const CaptureFormat& want, FrameCallback onFrame,
                          ResetCallback onReset) {
  Stop();
  Impl& m = *impl_;
  m.onFrame = std::move(onFrame);
  m.onReset = std::move(onReset);
  m.clock.Reset();
  m.status.Begin(dev.name);
  m.running = true;
  m.openThread = std::thread(&Impl::Open, &m, dev, want);
}

void CaptureClient::Impl::Open(CaptureDevice devInfo, CaptureFormat want) {
  @autoreleasepool {
    LogF("capture: opening \"%s\"", devInfo.name.c_str());
    if (!WaitForAccess(AVMediaTypeVideo)) {
      status.Fail("macOS blocked camera access, which VidBox needs for the capture card. Allow it in System "
                  "Settings > Privacy & Security > Camera.");
      return;
    }
    AVCaptureDevice* dev = [AVCaptureDevice deviceWithUniqueID:[NSString stringWithUTF8String:devInfo.link.c_str()]];
    if (!dev) { status.Fail("The capture card was disconnected."); return; }
    std::vector<CaptureFormat> formats;
    std::vector<unsigned> tags;
    EnumFormats(dev, formats, &tags);
    if (formats.empty()) { status.Fail("The capture card reports no video formats."); return; }
    int pick = -1;
    for (int i = 0; i < int(formats.size()); ++i) if (formats[i].Same(want)) { pick = i; break; }
    if (pick < 0) {
      pick = PickDefault(formats);
      if (want.width) LogF("capture: saved format %s not offered, using %s", want.Label().c_str(), formats[pick].Label().c_str());
    }
    const CaptureFormat& cf = formats[pick];
    AVCaptureDeviceFormat* fmt = dev.formats[tags[pick]];
    FourCharCode native = CMFormatDescriptionGetMediaSubType(fmt.formatDescription);
    FourCharCode outPf = Delivered(native) ? native : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;

    NSError* e = nil;
    AVCaptureDeviceInput* input = [AVCaptureDeviceInput deviceInputWithDevice:dev error:&e];
    if (!input) {
      status.Fail(std::string("Could not open the capture card (") + (e ? e.localizedDescription.UTF8String : "?") + ").");
      return;
    }
    session = [AVCaptureSession new];
    [session beginConfiguration];
    if (![session canAddInput:input]) {
      [session commitConfiguration];
      session = nil;
      status.Fail("The capture card is in use by another app. Close it and try again.");
      return;
    }
    [session addInput:input];
    output = [AVCaptureVideoDataOutput new];
    output.alwaysDiscardsLateVideoFrames = YES;
    output.videoSettings = @{(id)kCVPixelBufferPixelFormatTypeKey : @(outPf)};
    bridge = std::make_shared<CaptureBridge>();
    bridge->impl = this;
    delegate = [[VBCaptureDelegate alloc] initWithBridge:bridge];
    queue = dispatch_queue_create("app.vidbox.capture", DISPATCH_QUEUE_SERIAL);
    [output setSampleBufferDelegate:delegate queue:queue];
    if (![session canAddOutput:output]) {
      [session commitConfiguration];
      status.Fail("The capture card can't deliver video to VidBox.");
      return;
    }
    [session addOutput:output];
    [session commitConfiguration];
    if ([dev lockForConfiguration:&e]) {
      dev.activeFormat = fmt;
      CMTime dur = CMTimeMake(int64_t(cf.fpsDen), int32_t(cf.fpsNum));
      dev.activeVideoMinFrameDuration = dur;
      dev.activeVideoMaxFrameDuration = dur;
      [dev unlockForConfiguration];
    } else {
      LogF("capture: could not set the format (%s)", e ? e.localizedDescription.UTF8String : "?");
    }

    std::shared_ptr<CaptureBridge> b = bridge;
    observerError = [[NSNotificationCenter defaultCenter]
        addObserverForName:AVCaptureSessionRuntimeErrorNotification
                    object:session
                     queue:nil
                usingBlock:^(NSNotification* n) {
                  NSError* err = n.userInfo[AVCaptureSessionErrorKey];
                  std::lock_guard<std::mutex> l(b->mu);
                  if (b->impl)
                    b->impl->status.Fail(std::string("Capture stopped (") +
                                         (err ? err.localizedDescription.UTF8String : "?") + ").");
                }];
    observerGone = [[NSNotificationCenter defaultCenter]
        addObserverForName:AVCaptureDeviceWasDisconnectedNotification
                    object:dev
                     queue:nil
                usingBlock:^(NSNotification*) {
                  std::lock_guard<std::mutex> l(b->mu);
                  if (b->impl) b->impl->status.Fail("The capture card was disconnected.");
                }];
    status.SetOutputSubtype(SubtypeName(outPf));
    [session startRunning];
    if (!session.running) { status.Fail("The capture card did not start streaming."); return; }
    status.Opened(formats, cf);
    LogF("capture: streaming %s (native %s, output %s)", cf.Label().c_str(), FourCCString(native).c_str(),
         FourCCString(outPf).c_str());
  }
}

void CaptureClient::Impl::OnFrame(CMSampleBufferRef sb) {
  CVImageBufferRef pb = CMSampleBufferGetImageBuffer(sb);
  if (!pb) return;
  double now = NowSec();
  CMTime pts = CMSampleBufferGetPresentationTimeStamp(sb);
  double arrival = clock.Map(CMTIME_IS_VALID(pts) ? CMTimeGetSeconds(pts) : 0.0, now);
  CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
  OSType pf = CVPixelBufferGetPixelFormatType(pb);
  RawFrame f;
  f.width = int(CVPixelBufferGetWidth(pb));
  f.height = int(CVPixelBufferGetHeight(pb));
  CFTypeRef matrix = CVBufferCopyAttachment(pb, kCVImageBufferYCbCrMatrixKey, nullptr);
  if (matrix) {
    if (CFEqual(matrix, kCVImageBufferYCbCrMatrix_ITU_R_709_2)) f.bt709 = 1;
    else if (CFEqual(matrix, kCVImageBufferYCbCrMatrix_ITU_R_601_4)) f.bt709 = 0;
    CFRelease(matrix);
  }
  bool ok = true;
  switch (pf) {
    case kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange:
    case kCVPixelFormatType_420YpCbCr8BiPlanarFullRange: {
      f.format = RawFormat::NV12;
      f.fullRange = pf == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange ? 1 : 0;
      auto* y = static_cast<const uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(pb, 0));
      auto* uv = static_cast<const uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(pb, 1));
      size_t yb = CVPixelBufferGetBytesPerRowOfPlane(pb, 0), uvb = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
      size_t h = size_t(f.height), ch = (h + 1) / 2;
      if (!y || !uv) { ok = false; break; }
      if (uv == y + yb * h && uvb == yb) {
        f.data = y;
        f.size = yb * (h + ch);
      } else {
        // The pipeline wants the UV plane right after Y at the same pitch.
        stage.resize(yb * (h + ch));
        for (size_t r = 0; r < h; ++r) memcpy(stage.data() + r * yb, y + r * yb, yb);
        for (size_t r = 0; r < ch; ++r) memcpy(stage.data() + (h + r) * yb, uv + r * uvb, std::min(yb, uvb));
        f.data = stage.data();
        f.size = stage.size();
      }
      f.pitch = int(yb);
      break;
    }
    case kCVPixelFormatType_422YpCbCr8_yuvs:
    case kCVPixelFormatType_422YpCbCr8:
    case kCVPixelFormatType_32BGRA:
      f.format = pf == kCVPixelFormatType_32BGRA ? RawFormat::RGB32
               : pf == kCVPixelFormatType_422YpCbCr8 ? RawFormat::UYVY : RawFormat::YUY2;
      f.data = static_cast<const uint8_t*>(CVPixelBufferGetBaseAddress(pb));
      f.pitch = int(CVPixelBufferGetBytesPerRow(pb));
      f.size = size_t(f.pitch) * size_t(f.height);
      f.fullRange = pf == kCVPixelFormatType_32BGRA ? 1 : -1;
      ok = f.data != nullptr;
      break;
    default:
      ok = false;
  }
  if (ok && onFrame) onFrame(f, arrival);
  CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
  status.Frame(now);
}

void CaptureClient::Stop() {
  Impl& m = *impl_;
  if (m.openThread.joinable()) m.openThread.join();
  m.running = false;
  @autoreleasepool {
    if (m.bridge) {
      std::lock_guard<std::mutex> l(m.bridge->mu);
      m.bridge->impl = nullptr;
    }
    if (m.observerError) [[NSNotificationCenter defaultCenter] removeObserver:m.observerError];
    if (m.observerGone) [[NSNotificationCenter defaultCenter] removeObserver:m.observerGone];
    m.observerError = m.observerGone = nil;
    if (m.session) [m.session stopRunning];
    if (m.output) [m.output setSampleBufferDelegate:nil queue:nil];
    if (m.queue) dispatch_sync(m.queue, ^{});  // let a frame in flight finish
    m.session = nil;
    m.output = nil;
    m.delegate = nil;
    m.queue = nil;
    m.bridge.reset();
  }
  m.status.Stopped();
}
