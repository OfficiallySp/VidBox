// Parts of capture.h shared by every backend.
#include "capture.h"
#include "common.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

static bool SubtypeIsNative(const std::string& s) {
  return s == "NV12" || s == "YUY2" || s == "UYVY" || s == "I420" || s == "IYUV" || s == "RGB32" || s == "ARGB32" ||
         s == "MJPG";
}

bool CaptureFormat::Native() const { return SubtypeIsNative(subtype); }

std::string CaptureFormat::Label() const {
  char b[96];
  double f = Fps();
  if (std::fabs(f - std::round(f)) < 0.01) snprintf(b, sizeof(b), "%dx%d  %.0f fps  %s", width, height, f, subtype.c_str());
  else snprintf(b, sizeof(b), "%dx%d  %.2f fps  %s", width, height, f, subtype.c_str());
  std::string s = b;
#if defined(_WIN32)
  if (!Native()) s += " (converted by Windows)";
#elif defined(__APPLE__)
  if (!Native()) s += " (converted by macOS)";
#endif
  return s;
}

int CaptureClient::PickDefault(const std::vector<CaptureFormat>& formats) {
  auto rank = [](const std::string& s) {
    if (s == "NV12") return 4;
    if (s == "YUY2" || s == "UYVY" || s == "I420" || s == "IYUV") return 3;
    if (s == "RGB32" || s == "ARGB32") return 2;
    if (s == "MJPG") return 1;  // CPU decode
    return 0;
  };
  int best = -1;
  auto better = [&](const CaptureFormat& a, const CaptureFormat& b) {
    bool a60 = a.Fps() >= 49, b60 = b.Fps() >= 49;
    if (a60 != b60) return a60;
    long long aa = std::min<long long>(1LL * a.width * a.height, 3840LL * 2160);
    long long ba = std::min<long long>(1LL * b.width * b.height, 3840LL * 2160);
    if (aa != ba) return aa > ba;
    if (std::fabs(a.Fps() - b.Fps()) > 0.5) return a.Fps() > b.Fps();
    return rank(a.subtype) > rank(b.subtype);
  };
  for (int i = 0; i < int(formats.size()); ++i)
    if (best < 0 || better(formats[i], formats[best])) best = i;
  return best;
}

namespace capture_util {

// Frame rates worth offering. Cards often report dozens of odd rates (1.4, 7.5, 13.3...) per resolution;
// those only clutter the list. NTSC variants (23.976, 29.97, 59.94, 119.88) count as their whole rate.
int StandardRate(double fps) {
  static const int kRates[] = {24, 25, 30, 50, 60, 72, 75, 90, 100, 120, 144, 165, 180, 240};
  for (int r : kRates)
    if (std::fabs(fps - r) <= r * 0.0015) return r;  // 0.1% NTSC offset plus slack
  return 0;
}

// Keeps one format per subtype / size / standard rate (preferring the exact whole rate over its NTSC variant).
// Falls back to the full list when a device offers no standard rate at all.
void FilterRates(std::vector<CaptureFormat>& fmts, std::vector<unsigned>* tags) {
  std::vector<CaptureFormat> out;
  std::vector<unsigned> outTags;
  for (size_t i = 0; i < fmts.size(); ++i) {
    const CaptureFormat& f = fmts[i];
    int rate = StandardRate(f.Fps());
    if (!rate) continue;
    double err = std::fabs(f.Fps() - rate);
    int slot = -1;
    for (int k = 0; k < int(out.size()); ++k) {
      const CaptureFormat& o = out[k];
      if (o.subtype == f.subtype && o.width == f.width && o.height == f.height && StandardRate(o.Fps()) == rate) {
        slot = k;
        break;
      }
    }
    if (slot < 0) {
      out.push_back(f);
      if (tags) outTags.push_back((*tags)[i]);
    } else if (err < std::fabs(out[slot].Fps() - rate)) {
      out[slot] = f;
      if (tags) outTags[slot] = (*tags)[i];
    }
  }
  if (out.empty()) return;
  fmts = std::move(out);
  if (tags) *tags = std::move(outTags);
}

double ClockMapper::Map(double t, double now) {
  // The device timestamp has far less jitter than the delivery time.
  double prev = last_;
  last_ = t;
  if (t <= 0 || t <= prev) return now;
  double cand = now - t;
  if (!init_ || std::fabs(cand - offset_) > 0.1) { offset_ = cand; init_ = true; }
  else if (cand < offset_) offset_ = cand;      // follow the fastest delivery
  else offset_ += 0.002 * (cand - offset_);      // and slow drift
  return t + offset_;
}

void StatusTracker::Begin(const std::string& deviceName) {
  std::lock_guard<std::mutex> l(mu_);
  status_ = CaptureStatus();
  status_.running = true;
  status_.deviceName = deviceName;
  rate_ = RateCounter();
  lastFrame_ = 0;
}

void StatusTracker::Fail(const std::string& msg) {
  LogF("capture: %s", msg.c_str());
  std::lock_guard<std::mutex> l(mu_);
  status_.error = msg;
  status_.opened = false;
}

void StatusTracker::Opened(const std::vector<CaptureFormat>& formats, const CaptureFormat& format) {
  std::lock_guard<std::mutex> l(mu_);
  status_.formats = formats;
  status_.format = format;
  status_.opened = true;
}

void StatusTracker::SetOutputSubtype(const std::string& s) {
  std::lock_guard<std::mutex> l(mu_);
  status_.outputSubtype = s;
}

void StatusTracker::Frame(double now) {
  std::lock_guard<std::mutex> l(mu_);
  rate_.Tick(now);
  lastFrame_ = now;
}

void StatusTracker::Stopped() {
  std::lock_guard<std::mutex> l(mu_);
  if (status_.running) LogF("capture: stopped");
  status_.running = false;
  status_.opened = false;
  status_.signal = false;
}

CaptureStatus StatusTracker::Get() {
  double now = NowSec();
  std::lock_guard<std::mutex> l(mu_);
  CaptureStatus st = status_;
  st.fps = rate_.Rate(now);
  st.signal = st.opened && lastFrame_ > 0 && now - lastFrame_ < 1.0;
  return st;
}

}  // namespace capture_util
