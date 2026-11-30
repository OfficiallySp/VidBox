// capture.h on Media Foundation (Windows): asynchronous source reader.
#include "capture.h"
#include "common.h"

#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mferror.h>
#include <mfreadwrite.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <thread>

using Microsoft::WRL::ComPtr;
using namespace capture_util;

// ------------------------------------------------------------------ helpers

static void EnsureMf() {
  static std::once_flag once;
  std::call_once(once, [] {
    HRESULT hr = MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET);
    if (FAILED(hr)) LogF("capture: MFStartup failed 0x%08X", unsigned(hr));
  });
}

struct ComScope {
  bool uninit;
  ComScope() { uninit = SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED)); }
  ~ComScope() { if (uninit) CoUninitialize(); }
};

static std::string SubtypeName(const GUID& g) {
  if (g == MFVideoFormat_RGB32) return "RGB32";
  if (g == MFVideoFormat_ARGB32) return "ARGB32";
  if (g == MFVideoFormat_RGB24) return "RGB24";
  if (g == MFVideoFormat_RGB555) return "RGB555";
  if (g == MFVideoFormat_RGB565) return "RGB565";
  char s[5];
  for (int i = 0; i < 4; ++i) {
    char c = char((g.Data1 >> (8 * i)) & 0xFF);
    s[i] = (c >= 32 && c < 127) ? c : '?';
  }
  s[4] = 0;
  return s;
}

static bool ToRawFormat(const GUID& g, RawFormat* f) {
  if (g == MFVideoFormat_NV12) { *f = RawFormat::NV12; return true; }
  if (g == MFVideoFormat_YUY2) { *f = RawFormat::YUY2; return true; }
  if (g == MFVideoFormat_UYVY) { *f = RawFormat::UYVY; return true; }
  if (g == MFVideoFormat_I420 || g == MFVideoFormat_IYUV) { *f = RawFormat::I420; return true; }
  if (g == MFVideoFormat_RGB32 || g == MFVideoFormat_ARGB32) { *f = RawFormat::RGB32; return true; }
  if (g == MFVideoFormat_MJPG) { *f = RawFormat::MJPG; return true; }
  return false;
}

static std::string HrText(HRESULT hr) {
  char b[32];
  snprintf(b, sizeof(b), "0x%08X", unsigned(hr));
  return b;
}

static HRESULT CreateSource(const std::string& link, IMFMediaSource** out) {
  ComPtr<IMFAttributes> a;
  HRESULT hr = MFCreateAttributes(&a, 2);
  if (FAILED(hr)) return hr;
  a->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE, MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID);
  std::wstring wl = Widen(link);
  a->SetString(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK, wl.c_str());
  return MFCreateDeviceSource(a.Get(), out);
}

static std::string OpenErrorText(HRESULT hr) {
  if (hr == E_ACCESSDENIED)
    return "Windows blocked camera access. Turn on Settings > Privacy & security > Camera > "
           "\"Let desktop apps access your camera\".";
  if (hr == MF_E_HW_MFT_FAILED_START_STREAMING || hr == HRESULT(0xC00D3EA3L) ||
      hr == HRESULT_FROM_WIN32(ERROR_SHARING_VIOLATION))
    return "The capture card is in use by another app (OBS, Camera, a browser). Close it and try again.";
  if (hr == MF_E_VIDEO_RECORDING_DEVICE_INVALIDATED || hr == HRESULT_FROM_WIN32(ERROR_DEVICE_NOT_CONNECTED) ||
      hr == HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND))
    return "The capture card was disconnected.";
  return "Could not open the capture card (" + HrText(hr) + ").";
}

// Native formats, de-duplicated and limited to standard rates; `indices` receives the native media type index of each.
static void EnumFormats(IMFSourceReader* r, std::vector<CaptureFormat>& out, std::vector<unsigned>* indices) {
  std::vector<unsigned> tmpIdx;
  if (!indices) indices = &tmpIdx;
  for (DWORD i = 0;; ++i) {
    ComPtr<IMFMediaType> t;
    if (FAILED(r->GetNativeMediaType(DWORD(MF_SOURCE_READER_FIRST_VIDEO_STREAM), i, &t))) break;
    GUID sub = {};
    if (FAILED(t->GetGUID(MF_MT_SUBTYPE, &sub))) continue;
    CaptureFormat f;
    f.subtype = SubtypeName(sub);
    UINT32 w = 0, h = 0, n = 0, d = 1;
    MFGetAttributeSize(t.Get(), MF_MT_FRAME_SIZE, &w, &h);
    MFGetAttributeRatio(t.Get(), MF_MT_FRAME_RATE, &n, &d);
    if (!w || !h) continue;
    f.width = int(w);
    f.height = int(h);
    f.fpsNum = n;
    f.fpsDen = d ? d : 1;
    bool dup = false;
    for (auto& o : out) if (o.Same(f)) { dup = true; break; }
    if (dup) continue;
    out.push_back(f);
    indices->push_back(i);
  }
  FilterRates(out, indices);
}

// ------------------------------------------------------------------ state

class CaptureReaderCallback;

struct CaptureClient::Impl {
  std::atomic<bool> running{false};
  std::thread openThread;
  FrameCallback onFrame;
  ResetCallback onReset;

  std::mutex mu;              // guards reader/source/callback and the delivery path
  IMFSourceReader* reader = nullptr;
  IMFMediaSource* source = nullptr;
  CaptureReaderCallback* callback = nullptr;
  bool stopping = false;
  HANDLE flushEvent = nullptr;

  // current output type
  RawFormat rawFormat = RawFormat::NV12;
  int width = 0, height = 0;
  int stride = 0;
  int fullRange = -1, bt709 = -1;

  ClockMapper clock;
  StatusTracker status;

  void OpenThread(CaptureDevice dev, CaptureFormat want);
  bool ReadCurrentType();
  void RequestNext();
  void OnSample(HRESULT hr, DWORD flags, LONGLONG ts, IMFSample* sample);
  void OnFlushed() { if (flushEvent) SetEvent(flushEvent); }
};

// ------------------------------------------------------------------ async callback

class CaptureReaderCallback : public IMFSourceReaderCallback {
 public:
  explicit CaptureReaderCallback(CaptureClient::Impl* owner) : owner_(owner) {}
  void Detach() { std::lock_guard<std::mutex> l(mu_); owner_ = nullptr; }

  STDMETHODIMP QueryInterface(REFIID iid, void** ppv) override {
    if (iid == __uuidof(IUnknown) || iid == __uuidof(IMFSourceReaderCallback)) {
      *ppv = static_cast<IMFSourceReaderCallback*>(this);
      AddRef();
      return S_OK;
    }
    *ppv = nullptr;
    return E_NOINTERFACE;
  }
  STDMETHODIMP_(ULONG) AddRef() override { return ++refs_; }
  STDMETHODIMP_(ULONG) Release() override {
    ULONG r = --refs_;
    if (!r) delete this;
    return r;
  }
  STDMETHODIMP OnReadSample(HRESULT hr, DWORD, DWORD flags, LONGLONG ts, IMFSample* sample) override {
    std::lock_guard<std::mutex> l(mu_);
    if (owner_) owner_->OnSample(hr, flags, ts, sample);
    return S_OK;
  }
  STDMETHODIMP OnFlush(DWORD) override {
    std::lock_guard<std::mutex> l(mu_);
    if (owner_) owner_->OnFlushed();
    return S_OK;
  }
  STDMETHODIMP OnEvent(DWORD, IMFMediaEvent*) override { return S_OK; }

 private:
  std::atomic<ULONG> refs_{1};
  std::mutex mu_;
  CaptureClient::Impl* owner_;
};

// ------------------------------------------------------------------ enumeration

std::vector<CaptureDevice> CaptureClient::ListDevices() {
  EnsureMf();
  ComScope com;
  std::vector<CaptureDevice> out;
  ComPtr<IMFAttributes> a;
  if (FAILED(MFCreateAttributes(&a, 1))) return out;
  a->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE, MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID);
  IMFActivate** devs = nullptr;
  UINT32 count = 0;
  if (FAILED(MFEnumDeviceSources(a.Get(), &devs, &count))) return out;
  for (UINT32 i = 0; i < count; ++i) {
    WCHAR* name = nullptr;
    WCHAR* link = nullptr;
    UINT32 len = 0;
    devs[i]->GetAllocatedString(MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME, &name, &len);
    devs[i]->GetAllocatedString(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK, &link, &len);
    if (link) out.push_back({name ? Narrow(name) : "Video device", Narrow(link)});
    CoTaskMemFree(name);
    CoTaskMemFree(link);
    devs[i]->Release();
  }
  CoTaskMemFree(devs);
  return out;
}

std::vector<CaptureFormat> CaptureClient::ListFormats(const std::string& link, std::string* err) {
  EnsureMf();
  ComScope com;
  std::vector<CaptureFormat> out;
  ComPtr<IMFMediaSource> src;
  HRESULT hr = CreateSource(link, &src);
  if (FAILED(hr)) { if (err) *err = OpenErrorText(hr); return out; }
  ComPtr<IMFSourceReader> r;
  hr = MFCreateSourceReaderFromMediaSource(src.Get(), nullptr, &r);
  if (SUCCEEDED(hr)) EnumFormats(r.Get(), out, nullptr);
  else if (err) *err = OpenErrorText(hr);
  r.Reset();
  src->Shutdown();
  return out;
}

// ------------------------------------------------------------------ streaming

CaptureClient::CaptureClient() : impl_(std::make_unique<Impl>()) {}

CaptureClient::~CaptureClient() {
  Stop();
  if (impl_->flushEvent) CloseHandle(impl_->flushEvent);
}

bool CaptureClient::Running() const { return impl_->running; }
CaptureStatus CaptureClient::Status() { return impl_->status.Get(); }

void CaptureClient::Start(const CaptureDevice& dev, const CaptureFormat& want, FrameCallback onFrame,
                          ResetCallback onReset) {
  Stop();
  EnsureMf();
  Impl& m = *impl_;
  if (!m.flushEvent) m.flushEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  m.onFrame = std::move(onFrame);
  m.onReset = std::move(onReset);
  {
    std::lock_guard<std::mutex> l(m.mu);
    m.stopping = false;
    m.clock.Reset();
  }
  m.status.Begin(dev.name);
  m.running = true;
  m.openThread = std::thread(&Impl::OpenThread, &m, dev, want);
}

void CaptureClient::Impl::OpenThread(CaptureDevice dev, CaptureFormat want) {
  ComScope com;
  LogF("capture: opening \"%s\"", dev.name.c_str());
  ComPtr<IMFMediaSource> src;
  HRESULT hr = CreateSource(dev.link, &src);
  if (FAILED(hr)) { status.Fail(OpenErrorText(hr)); return; }

  auto* cb = new CaptureReaderCallback(this);
  ComPtr<IMFAttributes> a;
  MFCreateAttributes(&a, 4);
  a->SetUnknown(MF_SOURCE_READER_ASYNC_CALLBACK, cb);
  a->SetUINT32(MF_LOW_LATENCY, TRUE);
  a->SetUINT32(MF_SOURCE_READER_ENABLE_ADVANCED_VIDEO_PROCESSING, TRUE);  // for formats we can't convert ourselves
  a->SetUINT32(MF_SOURCE_READER_DISCONNECT_MEDIASOURCE_ON_SHUTDOWN, TRUE);
  ComPtr<IMFSourceReader> r;
  hr = MFCreateSourceReaderFromMediaSource(src.Get(), a.Get(), &r);
  if (FAILED(hr)) { cb->Release(); src->Shutdown(); status.Fail(OpenErrorText(hr)); return; }

  std::vector<CaptureFormat> formats;
  std::vector<unsigned> indices;
  EnumFormats(r.Get(), formats, &indices);
  if (formats.empty()) { cb->Release(); src->Shutdown(); status.Fail("The capture card reports no video formats."); return; }
  int pick = -1;
  for (int i = 0; i < int(formats.size()); ++i) if (formats[i].Same(want)) { pick = i; break; }
  if (pick < 0) {
    pick = PickDefault(formats);
    if (want.width) LogF("capture: saved format %s not offered, using %s", want.Label().c_str(), formats[pick].Label().c_str());
  }
  const DWORD stream = DWORD(MF_SOURCE_READER_FIRST_VIDEO_STREAM);
  r->SetStreamSelection(DWORD(MF_SOURCE_READER_ALL_STREAMS), FALSE);
  r->SetStreamSelection(stream, TRUE);
  ComPtr<IMFMediaType> native;
  hr = r->GetNativeMediaType(stream, DWORD(indices[pick]), &native);
  if (SUCCEEDED(hr)) hr = r->SetCurrentMediaType(stream, nullptr, native.Get());
  if (SUCCEEDED(hr) && !formats[pick].Native()) {
    // Let Windows decode/convert (H.264, HEVC, RGB24, P010, ...) to NV12.
    ComPtr<IMFMediaType> nv12;
    MFCreateMediaType(&nv12);
    nv12->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    nv12->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
    hr = r->SetCurrentMediaType(stream, nullptr, nv12.Get());
    if (FAILED(hr)) {
      cb->Release();
      src->Shutdown();
      status.Fail("Windows can't convert " + formats[pick].subtype + " from this capture card. Pick another format.");
      return;
    }
  }
  if (FAILED(hr)) { cb->Release(); src->Shutdown(); status.Fail(OpenErrorText(hr)); return; }

  std::lock_guard<std::mutex> l(mu);
  reader = r.Detach();
  source = src.Detach();
  callback = cb;
  if (!ReadCurrentType()) {
    status.Fail("Unsupported output format from the capture card.");
    return;  // Stop() releases everything
  }
  status.Opened(formats, formats[pick]);
  LogF("capture: streaming %s", formats[pick].Label().c_str());
  RequestNext();
}

bool CaptureClient::Impl::ReadCurrentType() {
  ComPtr<IMFMediaType> t;
  if (FAILED(reader->GetCurrentMediaType(DWORD(MF_SOURCE_READER_FIRST_VIDEO_STREAM), &t))) return false;
  GUID sub = {};
  t->GetGUID(MF_MT_SUBTYPE, &sub);
  if (!ToRawFormat(sub, &rawFormat)) {
    LogF("capture: output subtype %s not handled", SubtypeName(sub).c_str());
    return false;
  }
  UINT32 w = 0, h = 0;
  MFGetAttributeSize(t.Get(), MF_MT_FRAME_SIZE, &w, &h);
  width = int(w);
  height = int(h);
  UINT32 st = 0;
  if (SUCCEEDED(t->GetUINT32(MF_MT_DEFAULT_STRIDE, &st))) stride = int(INT32(st));
  else {
    LONG s = 0;
    stride = SUCCEEDED(MFGetStrideForBitmapInfoHeader(sub.Data1, w, &s)) ? int(s) : 0;
  }
  UINT32 range = 0, matrix = 0;
  fullRange = SUCCEEDED(t->GetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, &range))
                  ? (range == MFNominalRange_0_255 ? 1 : range == MFNominalRange_16_235 ? 0 : -1)
                  : -1;
  bt709 = SUCCEEDED(t->GetUINT32(MF_MT_YUV_MATRIX, &matrix))
              ? (matrix == MFVideoTransferMatrix_BT709 ? 1 : matrix == MFVideoTransferMatrix_BT601 ? 0 : -1)
              : -1;
  status.SetOutputSubtype(SubtypeName(sub));
  LogF("capture: output %s %dx%d stride %d range %d matrix %d", SubtypeName(sub).c_str(), width, height, stride,
       fullRange, bt709);
  return width > 0 && height > 0;
}

void CaptureClient::Impl::RequestNext() {
  HRESULT hr = reader->ReadSample(DWORD(MF_SOURCE_READER_FIRST_VIDEO_STREAM), 0, nullptr, nullptr, nullptr, nullptr);
  if (FAILED(hr)) status.Fail("Capture stopped (" + HrText(hr) + ").");
}

void CaptureClient::Impl::OnSample(HRESULT hr, DWORD flags, LONGLONG ts, IMFSample* sample) {
  std::lock_guard<std::mutex> l(mu);
  if (stopping || !reader) return;
  if (FAILED(hr) || (flags & MF_SOURCE_READERF_ERROR)) {
    status.Fail(FAILED(hr) ? OpenErrorText(hr) : "The capture card stopped streaming.");
    return;
  }
  if (flags & MF_SOURCE_READERF_ENDOFSTREAM) { status.Fail("The capture card ended the stream."); return; }
  if (flags & (MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED | MF_SOURCE_READERF_NATIVEMEDIATYPECHANGED)) {
    if (!ReadCurrentType()) { status.Fail("The capture card switched to an unsupported format."); return; }
    clock.Reset();
    if (onReset) onReset();
  }
  if (sample) {
    double now = NowSec();
    double arrival = clock.Map(ts * 1e-7, now);

    ComPtr<IMFMediaBuffer> buf;
    if (SUCCEEDED(sample->GetBufferByIndex(0, &buf)) || SUCCEEDED(sample->ConvertToContiguousBuffer(&buf))) {
      RawFrame f;
      f.format = rawFormat;
      f.width = width;
      f.height = height;
      f.fullRange = fullRange;
      f.bt709 = bt709;
      bool planar = rawFormat == RawFormat::NV12 || rawFormat == RawFormat::I420;
      ComPtr<IMF2DBuffer> b2;
      bool locked2d = false;
      BYTE* data = nullptr;
      DWORD len = 0;
      if (!planar && rawFormat != RawFormat::MJPG && SUCCEEDED(buf.As(&b2))) {
        // Single plane: Lock2D gives the real pitch and orientation.
        LONG pitch = 0;
        if (SUCCEEDED(b2->Lock2D(&data, &pitch))) {
          locked2d = true;
          f.pitch = int(pitch);
          f.data = pitch < 0 ? data + LONG_PTR(pitch) * (height - 1) : data;
          f.size = size_t(pitch < 0 ? -pitch : pitch) * height;
        }
      }
      if (!locked2d) {
        DWORD maxLen = 0;
        if (SUCCEEDED(buf->Lock(&data, &maxLen, &len))) {
          f.data = data;
          f.size = len;
          if (rawFormat == RawFormat::MJPG) f.pitch = 0;
          else if (b2 || SUCCEEDED(buf.As(&b2))) {
            // A 2D buffer locked with Lock() is in contiguous format: minimum stride, top-down.
            int bpp = rawFormat == RawFormat::RGB32 ? 4 : planar ? 1 : 2;
            f.pitch = width * bpp;
          } else {
            int bpp = rawFormat == RawFormat::RGB32 ? 4 : planar ? 1 : 2;
            int s = stride ? stride : width * bpp;
            if (rawFormat != RawFormat::RGB32 && s < 0) s = -s;
            f.pitch = s;
          }
        } else {
          data = nullptr;
        }
      }
      if (f.data && onFrame) onFrame(f, arrival);
      if (locked2d) b2->Unlock2D();
      else if (data) buf->Unlock();
      status.Frame(now);
    }
  }
  RequestNext();
}

void CaptureClient::Stop() {
  Impl& m = *impl_;
  if (m.openThread.joinable()) m.openThread.join();
  m.running = false;
  IMFSourceReader* r;
  IMFMediaSource* s;
  CaptureReaderCallback* cb;
  {
    std::lock_guard<std::mutex> l(m.mu);
    m.stopping = true;
    r = m.reader;
    s = m.source;
    cb = m.callback;
    m.reader = nullptr;
    m.source = nullptr;
    m.callback = nullptr;
  }
  if (r && m.flushEvent) {
    ResetEvent(m.flushEvent);
    if (SUCCEEDED(r->Flush(DWORD(MF_SOURCE_READER_ALL_STREAMS)))) WaitForSingleObject(m.flushEvent, 2000);
  }
  if (cb) cb->Detach();
  if (r) r->Release();
  if (s) { s->Shutdown(); s->Release(); }
  if (cb) cb->Release();
  m.status.Stopped();
}
