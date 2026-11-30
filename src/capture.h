#pragma once
// Capture card (UVC video device) source.
//   Windows  platform/win32/capture_mf.cpp     Media Foundation source reader (async)
//   Linux    platform/linux/capture_v4l2.cpp   V4L2 memory-mapped streaming
//   macOS    platform/macos/capture_avf.mm     AVFoundation capture session
// Frames are delivered on a backend thread, one at a time, in host memory.
#include "pipeline.h"

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

struct CaptureDevice {
  std::string name;  // friendly name (UTF-8)
  std::string link;  // stable id (Windows symbolic link, /dev/v4l/by-id path, AVCaptureDevice uniqueID)
};

struct CaptureFormat {
  std::string subtype;      // FourCC-style name ("NV12", "YUY2", "MJPG", ...)
  int width = 0, height = 0;
  unsigned fpsNum = 0, fpsDen = 1;
  double Fps() const { return fpsDen ? double(fpsNum) / fpsDen : 0.0; }
  bool Native() const;      // converted on the GPU / decoded by us, vs. converted by the OS
  std::string Label() const;
  bool Same(const CaptureFormat& o) const {
    return subtype == o.subtype && width == o.width && height == o.height && fpsNum == o.fpsNum && fpsDen == o.fpsDen;
  }
};

struct CaptureStatus {
  bool running = false;     // Start() called and not stopped
  bool opened = false;      // device opened and streaming requested
  bool signal = false;      // frames arrived recently
  std::string error;
  std::string deviceName;
  CaptureFormat format;     // what the device is delivering
  std::string outputSubtype;// what we receive (differs when the OS converts)
  double fps = 0;           // measured
  std::vector<CaptureFormat> formats;
};

class CaptureClient {
 public:
  using FrameCallback = std::function<void(const RawFrame& f, double arrival)>;
  using ResetCallback = std::function<void()>;

  CaptureClient();
  ~CaptureClient();

  static std::vector<CaptureDevice> ListDevices();
  static std::vector<CaptureFormat> ListFormats(const std::string& link, std::string* err);
  // Highest frame rate (>= 50 preferred), then largest picture, then cheapest pixel format.
  static int PickDefault(const std::vector<CaptureFormat>& formats);

  // Opens the device on a background thread. `want` is matched against the device's formats; if it isn't
  // offered, PickDefault is used.
  void Start(const CaptureDevice& dev, const CaptureFormat& want, FrameCallback onFrame, ResetCallback onReset);
  void Stop();
  CaptureStatus Status();
  bool Running() const;

  struct Impl;

 private:
  std::unique_ptr<Impl> impl_;
};

// Shared by the backends (capture_common.cpp).
namespace capture_util {
// The whole frame rate a format's rate stands for (59.94 -> 60), or 0 for odd rates (7.5, 13.3, ...).
int StandardRate(double fps);
// Keeps one format per subtype / size / standard rate. `tags` (optional) are kept parallel to `fmts`.
void FilterRates(std::vector<CaptureFormat>& fmts, std::vector<unsigned>* tags);
// Device timestamp (seconds, any epoch) -> NowSec clock, following the fastest delivery and slow drift.
class ClockMapper {
 public:
  double Map(double deviceTime, double now);
  void Reset() { init_ = false; last_ = -1; }
 private:
  double offset_ = 0, last_ = -1;
  bool init_ = false;
};
// Running status (frame rate, signal) kept by every backend.
class StatusTracker {
 public:
  void Begin(const std::string& deviceName);
  void Fail(const std::string& msg);
  void Opened(const std::vector<CaptureFormat>& formats, const CaptureFormat& format);
  void SetOutputSubtype(const std::string& s);
  void Frame(double now);
  void Stopped();
  CaptureStatus Get();
 private:
  std::mutex mu_;
  CaptureStatus status_;
  RateCounter rate_;
  double lastFrame_ = 0;
};
}  // namespace capture_util
