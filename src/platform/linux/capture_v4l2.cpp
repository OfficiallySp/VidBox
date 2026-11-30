// capture.h on V4L2 (Linux): memory-mapped streaming from /dev/video*.
//
// Formats VidBox converts on the GPU (NV12, YUYV, UYVY, YU12, BGRX) or decodes (MJPEG) are offered; anything else
// is left out, since there is no OS converter to fall back on. Buffer timestamps are CLOCK_MONOTONIC, the same
// clock as NowSec, but still go through the clock mapper in case a driver uses another.
#include "capture.h"
#include "common.h"

#include <linux/videodev2.h>

#include <dirent.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <filesystem>
#include <thread>

using namespace capture_util;
namespace fs = std::filesystem;

namespace {

int Xioctl(int fd, unsigned long req, void* arg) {
  int r;
  do r = ioctl(fd, req, arg);
  while (r == -1 && errno == EINTR);
  return r;
}

std::string FourCC(uint32_t f) {
  char s[5] = {char(f & 255), char((f >> 8) & 255), char((f >> 16) & 255), char((f >> 24) & 255), 0};
  for (int i = 0; i < 4; ++i) if (s[i] < 32 || s[i] > 126) s[i] = '?';
  std::string r = s;
  while (!r.empty() && r.back() == ' ') r.pop_back();
  return r;
}

// V4L2 pixel format -> the subtype names the rest of VidBox uses.
bool ToSubtype(uint32_t pf, std::string* name, RawFormat* raw) {
  switch (pf) {
    case V4L2_PIX_FMT_NV12: *name = "NV12"; *raw = RawFormat::NV12; return true;
    case V4L2_PIX_FMT_YUYV: *name = "YUY2"; *raw = RawFormat::YUY2; return true;
    case V4L2_PIX_FMT_UYVY: *name = "UYVY"; *raw = RawFormat::UYVY; return true;
    case V4L2_PIX_FMT_YUV420: *name = "I420"; *raw = RawFormat::I420; return true;
    case V4L2_PIX_FMT_MJPEG: *name = "MJPG"; *raw = RawFormat::MJPG; return true;
    case V4L2_PIX_FMT_XBGR32: *name = "RGB32"; *raw = RawFormat::RGB32; return true;  // B G R X in memory
    case V4L2_PIX_FMT_ABGR32: *name = "RGB32"; *raw = RawFormat::RGB32; return true;
    case V4L2_PIX_FMT_BGR32: *name = "RGB32"; *raw = RawFormat::RGB32; return true;
  }
  return false;
}

uint32_t FromSubtype(const std::string& s) {
  if (s == "NV12") return V4L2_PIX_FMT_NV12;
  if (s == "YUY2") return V4L2_PIX_FMT_YUYV;
  if (s == "UYVY") return V4L2_PIX_FMT_UYVY;
  if (s == "I420") return V4L2_PIX_FMT_YUV420;
  if (s == "MJPG") return V4L2_PIX_FMT_MJPEG;
  return 0;
}

std::string OpenErrorText(int err, const std::string& path) {
  if (err == EACCES || err == EPERM)
    return "No permission to open " + path + ". Add your user to the \"video\" group (sudo usermod -aG video $USER) "
           "and log in again.";
  if (err == EBUSY) return "The capture card is in use by another app (OBS, a browser). Close it and try again.";
  if (err == ENOENT || err == ENODEV || err == ENXIO) return "The capture card was disconnected.";
  return std::string("Could not open the capture card (") + strerror(err) + ").";
}

// /dev/v4l/by-id links survive reboots and replugging (by-path for devices without a serial).
std::string StableLink(const std::string& dev) {
  std::error_code ec;
  for (const char* dir : {"/dev/v4l/by-id", "/dev/v4l/by-path"}) {
    for (auto& e : fs::directory_iterator(dir, ec)) {
      fs::path target = fs::canonical(e.path(), ec);
      if (!ec && target == fs::path(dev)) return e.path().string();
    }
  }
  return dev;
}

bool IsCaptureNode(int fd, std::string* card) {
  v4l2_capability cap{};
  if (Xioctl(fd, VIDIOC_QUERYCAP, &cap) != 0) return false;
  uint32_t caps = (cap.capabilities & V4L2_CAP_DEVICE_CAPS) ? cap.device_caps : cap.capabilities;
  // Each UVC device has a metadata node too; only the one with video capture and streaming counts.
  if (!(caps & V4L2_CAP_VIDEO_CAPTURE) || !(caps & V4L2_CAP_STREAMING)) return false;
  if (card) *card = reinterpret_cast<const char*>(cap.card);
  return true;
}

void EnumFormats(int fd, std::vector<CaptureFormat>& out) {
  for (uint32_t fi = 0;; ++fi) {
    v4l2_fmtdesc desc{};
    desc.index = fi;
    desc.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (Xioctl(fd, VIDIOC_ENUM_FMT, &desc) != 0) break;
    std::string name;
    RawFormat raw;
    if (!ToSubtype(desc.pixelformat, &name, &raw)) continue;
    for (uint32_t si = 0;; ++si) {
      v4l2_frmsizeenum sz{};
      sz.index = si;
      sz.pixel_format = desc.pixelformat;
      if (Xioctl(fd, VIDIOC_ENUM_FRAMESIZES, &sz) != 0) break;
      if (sz.type != V4L2_FRMSIZE_TYPE_DISCRETE) {
        // Stepwise sizes are rare on capture cards; offer the largest.
        sz.discrete.width = sz.stepwise.max_width;
        sz.discrete.height = sz.stepwise.max_height;
      }
      for (uint32_t ii = 0;; ++ii) {
        v4l2_frmivalenum iv{};
        iv.index = ii;
        iv.pixel_format = desc.pixelformat;
        iv.width = sz.discrete.width;
        iv.height = sz.discrete.height;
        if (Xioctl(fd, VIDIOC_ENUM_FRAMEINTERVALS, &iv) != 0) break;
        uint32_t num, den;  // interval = num / den seconds
        if (iv.type == V4L2_FRMIVAL_TYPE_DISCRETE) { num = iv.discrete.numerator; den = iv.discrete.denominator; }
        else { num = iv.stepwise.min.numerator; den = iv.stepwise.min.denominator; }
        if (!num || !den) continue;
        CaptureFormat f;
        f.subtype = name;
        f.width = int(sz.discrete.width);
        f.height = int(sz.discrete.height);
        f.fpsNum = den;
        f.fpsDen = num;
        bool dup = false;
        for (auto& o : out) if (o.Same(f)) { dup = true; break; }
        if (!dup) out.push_back(f);
        if (iv.type != V4L2_FRMIVAL_TYPE_DISCRETE) break;
      }
      if (sz.type != V4L2_FRMSIZE_TYPE_DISCRETE) break;
    }
  }
  FilterRates(out, nullptr);
}

std::string ResolvePath(const std::string& link) {
  std::error_code ec;
  fs::path p = fs::canonical(link, ec);
  return ec ? link : p.string();
}

}  // namespace

// ------------------------------------------------------------------ state

struct CaptureClient::Impl {
  std::atomic<bool> running{false};
  std::atomic<bool> stopRequested{false};
  std::thread thread;
  FrameCallback onFrame;
  ResetCallback onReset;
  StatusTracker status;
  ClockMapper clock;

  void Run(CaptureDevice dev, CaptureFormat want);
};

std::vector<CaptureDevice> CaptureClient::ListDevices() {
  std::vector<CaptureDevice> out;
  std::vector<std::string> nodes;
  std::error_code ec;
  for (auto& e : fs::directory_iterator("/dev", ec)) {
    std::string n = e.path().filename().string();
    if (n.rfind("video", 0) == 0) nodes.push_back(e.path().string());
  }
  std::sort(nodes.begin(), nodes.end(), [](const std::string& a, const std::string& b) {
    return a.size() != b.size() ? a.size() < b.size() : a < b;
  });
  for (auto& n : nodes) {
    int fd = open(n.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) continue;
    std::string card;
    if (IsCaptureNode(fd, &card)) out.push_back({card.empty() ? "Video device" : card, StableLink(n)});
    close(fd);
  }
  return out;
}

std::vector<CaptureFormat> CaptureClient::ListFormats(const std::string& link, std::string* err) {
  std::vector<CaptureFormat> out;
  std::string path = ResolvePath(link);
  int fd = open(path.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC);
  if (fd < 0) { if (err) *err = OpenErrorText(errno, path); return out; }
  EnumFormats(fd, out);
  close(fd);
  if (out.empty() && err) *err = "The capture card offers no format VidBox can use.";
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
  m.stopRequested = false;
  m.running = true;
  m.thread = std::thread(&Impl::Run, &m, dev, want);
}

void CaptureClient::Stop() {
  Impl& m = *impl_;
  m.stopRequested = true;
  if (m.thread.joinable()) m.thread.join();
  m.running = false;
  m.status.Stopped();
}

void CaptureClient::Impl::Run(CaptureDevice dev, CaptureFormat want) {
  std::string path = ResolvePath(dev.link);
  LogF("capture: opening \"%s\" (%s)", dev.name.c_str(), path.c_str());
  int fd = open(path.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC);
  if (fd < 0) { status.Fail(OpenErrorText(errno, path)); return; }

  struct Buf { void* p = MAP_FAILED; size_t len = 0; };
  std::vector<Buf> bufs;
  bool streaming = false;
  auto cleanup = [&]() {
    if (streaming) {
      v4l2_buf_type t = V4L2_BUF_TYPE_VIDEO_CAPTURE;
      Xioctl(fd, VIDIOC_STREAMOFF, &t);
    }
    for (auto& b : bufs) if (b.p != MAP_FAILED) munmap(b.p, b.len);
    v4l2_requestbuffers rb{};
    rb.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    rb.memory = V4L2_MEMORY_MMAP;
    rb.count = 0;
    Xioctl(fd, VIDIOC_REQBUFS, &rb);
    close(fd);
  };

  std::vector<CaptureFormat> formats;
  EnumFormats(fd, formats);
  if (formats.empty()) { status.Fail("The capture card offers no format VidBox can use."); cleanup(); return; }
  int pick = -1;
  for (int i = 0; i < int(formats.size()); ++i) if (formats[i].Same(want)) { pick = i; break; }
  if (pick < 0) {
    pick = PickDefault(formats);
    if (want.width) LogF("capture: saved format %s not offered, using %s", want.Label().c_str(), formats[pick].Label().c_str());
  }
  const CaptureFormat& cf = formats[pick];

  v4l2_format fmt{};
  fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
  fmt.fmt.pix.width = uint32_t(cf.width);
  fmt.fmt.pix.height = uint32_t(cf.height);
  fmt.fmt.pix.pixelformat = FromSubtype(cf.subtype);
  if (!fmt.fmt.pix.pixelformat) {
    // RGB32: whichever 32-bit BGR variant the device listed.
    v4l2_fmtdesc d{};
    d.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    for (d.index = 0; Xioctl(fd, VIDIOC_ENUM_FMT, &d) == 0; ++d.index) {
      std::string n;
      RawFormat r;
      if (ToSubtype(d.pixelformat, &n, &r) && n == cf.subtype) { fmt.fmt.pix.pixelformat = d.pixelformat; break; }
    }
  }
  fmt.fmt.pix.field = V4L2_FIELD_ANY;
  if (Xioctl(fd, VIDIOC_S_FMT, &fmt) != 0) {
    status.Fail(errno == EBUSY ? OpenErrorText(EBUSY, path) : "The capture card refused the format " + cf.Label() + ".");
    cleanup();
    return;
  }
  v4l2_streamparm parm{};
  parm.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
  parm.parm.capture.timeperframe.numerator = cf.fpsDen;
  parm.parm.capture.timeperframe.denominator = cf.fpsNum;
  Xioctl(fd, VIDIOC_S_PARM, &parm);

  std::string outName;
  RawFormat raw = RawFormat::NV12;
  if (!ToSubtype(fmt.fmt.pix.pixelformat, &outName, &raw)) {
    status.Fail("The capture card switched to an unsupported format (" + FourCC(fmt.fmt.pix.pixelformat) + ").");
    cleanup();
    return;
  }
  int width = int(fmt.fmt.pix.width), height = int(fmt.fmt.pix.height);
  int pitch = int(fmt.fmt.pix.bytesperline);
  int fullRange = fmt.fmt.pix.quantization == V4L2_QUANTIZATION_FULL_RANGE ? 1
                : fmt.fmt.pix.quantization == V4L2_QUANTIZATION_LIM_RANGE ? 0 : -1;
  int bt709 = fmt.fmt.pix.ycbcr_enc == V4L2_YCBCR_ENC_709 ? 1 : fmt.fmt.pix.ycbcr_enc == V4L2_YCBCR_ENC_601 ? 0 : -1;
  status.SetOutputSubtype(outName);

  v4l2_requestbuffers rb{};
  rb.count = 4;
  rb.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
  rb.memory = V4L2_MEMORY_MMAP;
  if (Xioctl(fd, VIDIOC_REQBUFS, &rb) != 0 || rb.count < 2) {
    status.Fail(OpenErrorText(errno ? errno : ENOMEM, path));
    cleanup();
    return;
  }
  bufs.resize(rb.count);
  for (uint32_t i = 0; i < rb.count; ++i) {
    v4l2_buffer b{};
    b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    b.memory = V4L2_MEMORY_MMAP;
    b.index = i;
    if (Xioctl(fd, VIDIOC_QUERYBUF, &b) != 0) { status.Fail("Could not map the capture buffers."); cleanup(); return; }
    bufs[i].len = b.length;
    bufs[i].p = mmap(nullptr, b.length, PROT_READ | PROT_WRITE, MAP_SHARED, fd, b.m.offset);
    if (bufs[i].p == MAP_FAILED) { status.Fail("Could not map the capture buffers."); cleanup(); return; }
    if (Xioctl(fd, VIDIOC_QBUF, &b) != 0) { status.Fail("Could not queue the capture buffers."); cleanup(); return; }
  }
  v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
  if (Xioctl(fd, VIDIOC_STREAMON, &type) != 0) { status.Fail(OpenErrorText(errno, path)); cleanup(); return; }
  streaming = true;
  status.Opened(formats, cf);
  LogF("capture: streaming %s (output %s %dx%d pitch %d range %d matrix %d)", cf.Label().c_str(), outName.c_str(),
       width, height, pitch, fullRange, bt709);

  while (!stopRequested) {
    pollfd p{fd, POLLIN, 0};
    int r = poll(&p, 1, 200);
    if (r < 0 && errno != EINTR) { status.Fail("Capture stopped (poll failed)."); break; }
    if (r <= 0) continue;
    if (p.revents & (POLLERR | POLLHUP)) { status.Fail("The capture card was disconnected."); break; }
    v4l2_buffer b{};
    b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    b.memory = V4L2_MEMORY_MMAP;
    if (Xioctl(fd, VIDIOC_DQBUF, &b) != 0) {
      if (errno == EAGAIN) continue;
      status.Fail(errno == ENODEV ? "The capture card was disconnected." : "The capture card stopped streaming.");
      break;
    }
    double now = NowSec();
    double ts = double(b.timestamp.tv_sec) + b.timestamp.tv_usec * 1e-6;
    double arrival = clock.Map(ts, now);
    if (!(b.flags & V4L2_BUF_FLAG_ERROR) && b.bytesused > 0 && onFrame) {
      RawFrame f;
      f.format = raw;
      f.data = static_cast<const uint8_t*>(bufs[b.index].p);
      f.size = b.bytesused;
      f.width = width;
      f.height = height;
      f.pitch = raw == RawFormat::MJPG ? 0 : pitch;
      f.fullRange = fullRange;
      f.bt709 = bt709;
      onFrame(f, arrival);
    }
    status.Frame(now);
    if (Xioctl(fd, VIDIOC_QBUF, &b) != 0) { status.Fail("The capture card stopped streaming."); break; }
  }
  cleanup();
}
