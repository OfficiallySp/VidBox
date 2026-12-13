#include "decoder.h"
#include "common.h"

#if defined(VIDBOX_GPU_D3D12)
// Before FFmpeg's D3D12VA header, which includes these inside its extern "C".
#include <windows.h>
#include <d3d12.h>
#include <d3d12sdklayers.h>
#include <d3d12video.h>
#endif

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/hwcontext.h>
#include <libavutil/pixdesc.h>
#include <libavutil/opt.h>
#if defined(VIDBOX_GPU_D3D12)
#include <libavutil/hwcontext_d3d12va.h>
#endif
}

#if defined(VIDBOX_GPU_D3D12)
#include "platform/win32/gpu_d3d12.h"
#endif

#include <cstdint>
#include <cstring>

namespace {

// The hardware decoder for the GPU backend in use.
struct HwKind {
  AVHWDeviceType type;
  AVPixelFormat format;
  const char* name;
};

HwKind PickHw() {
#if defined(VIDBOX_GPU_D3D12)
  if (gpu::ActiveBackend() == gpu::Backend::D3D12) return {AV_HWDEVICE_TYPE_D3D12VA, AV_PIX_FMT_D3D12, "D3D12VA"};
#endif
#if defined(VIDBOX_GPU_CUDA)
  return {AV_HWDEVICE_TYPE_CUDA, AV_PIX_FMT_CUDA, "NVDEC"};
#else
  return {AV_HWDEVICE_TYPE_VIDEOTOOLBOX, AV_PIX_FMT_VIDEOTOOLBOX, "VideoToolbox"};
#endif
}

// ctx->opaque holds the wanted hardware format (OpenCodec).
enum AVPixelFormat GetHwFormat(AVCodecContext* ctx, const enum AVPixelFormat* fmts) {
  auto want = AVPixelFormat(reinterpret_cast<intptr_t>(ctx->opaque));
  for (const enum AVPixelFormat* p = fmts; *p != AV_PIX_FMT_NONE; ++p)
    if (*p == want) return *p;
  LogF("decoder: %s surface format not offered, using software", av_get_pix_fmt_name(want));
  return fmts[0];
}

#if defined(VIDBOX_GPU_D3D12)
// A D3D12VA device on the renderer's ID3D12Device, so decoded textures can be read by our compute queues.
int CreateD3D12Device(AVBufferRef** out) {
  ID3D12Device* dev = gpu_d3d12::Device();
  if (!dev) return AVERROR(ENODEV);
  AVBufferRef* ref = av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_D3D12VA);
  if (!ref) return AVERROR(ENOMEM);
  auto* dc = reinterpret_cast<AVHWDeviceContext*>(ref->data);
  dev->AddRef();
  static_cast<AVD3D12VADeviceContext*>(dc->hwctx)->device = dev;
  // FFmpeg releases the device only when it created it; this reference is ours to drop.
  dc->free = [](AVHWDeviceContext* c) {
    auto* hc = static_cast<AVD3D12VADeviceContext*>(c->hwctx);
    if (hc->device) hc->device->Release();
    hc->device = nullptr;
  };
  int r = av_hwdevice_ctx_init(ref);
  if (r < 0) {
    av_buffer_unref(&ref);
    return r;
  }
  *out = ref;
  return 0;
}
#endif

}  // namespace

VideoDecoder::~VideoDecoder() { Shutdown(); }

void VideoDecoder::Shutdown() {
  if (ctx_) avcodec_free_context(&ctx_);
  if (hwDevice_) av_buffer_unref(&hwDevice_);
  if (frame_) av_frame_free(&frame_);
  if (pkt_) av_packet_free(&pkt_);
  if (swFrame_) av_frame_free(&swFrame_);
  if (stage_) { gpu::Free(stage_); stage_ = nullptr; stageSize_ = 0; }
}

bool VideoDecoder::Init(int gpuDevice, GpuStream stream, std::string* err, Codec codec) {
  device_ = gpuDevice;
  stream_ = stream;
  codec_ = codec;
  if (!frame_) frame_ = av_frame_alloc();
  if (!pkt_) pkt_ = av_packet_alloc();
  if (codec == Codec::Mjpeg) {
    // MJPEG from capture cards is often 4:2:2, which NVDEC paths don't reliably return as NV12.
    if (OpenCodec(false)) return true;
    if (err) *err = "Could not open an MJPEG decoder";
    return false;
  }
  if (OpenCodec(true)) return true;
  LogF("decoder: %s unavailable, falling back to software decode", PickHw().name);
  if (OpenCodec(false)) return true;
  if (err) *err = "Could not open an H.264 decoder";
  return false;
}

bool VideoDecoder::OpenCodec(bool useHw) {
  if (ctx_) avcodec_free_context(&ctx_);
  if (hwDevice_) av_buffer_unref(&hwDevice_);
  hw_ = false;

  const AVCodec* codec = avcodec_find_decoder(codec_ == Codec::Mjpeg ? AV_CODEC_ID_MJPEG : AV_CODEC_ID_H264);
  if (!codec) return false;
  ctx_ = avcodec_alloc_context3(codec);
  ctx_->flags |= AV_CODEC_FLAG_LOW_DELAY;
  ctx_->flags2 |= AV_CODEC_FLAG2_FAST;
  ctx_->err_recognition = 0;

  if (useHw) {
    static bool listed = false;
    if (!listed) {
      listed = true;
      std::string types;
      for (AVHWDeviceType t = av_hwdevice_iterate_types(AV_HWDEVICE_TYPE_NONE); t != AV_HWDEVICE_TYPE_NONE;
           t = av_hwdevice_iterate_types(t))
        types += std::string(av_hwdevice_get_type_name(t)) + " ";
      LogF("decoder: FFmpeg %s, hw device types: %s", av_version_info(), types.c_str());
    }
    HwKind hw = PickHw();
    int r = 0;
#if defined(VIDBOX_GPU_D3D12)
    if (hw.type == AV_HWDEVICE_TYPE_D3D12VA) r = CreateD3D12Device(&hwDevice_);
    else
#endif
    {
      AVDictionary* opts = nullptr;
      std::string dev;
#if defined(VIDBOX_GPU_CUDA)
      if (hw.type == AV_HWDEVICE_TYPE_CUDA) {
        av_dict_set(&opts, "primary_ctx", "1", 0);  // share the CUDA primary context with our kernels
        dev = std::to_string(device_);
      }
#endif
      r = av_hwdevice_ctx_create(&hwDevice_, hw.type, dev.empty() ? nullptr : dev.c_str(), opts, 0);
      av_dict_free(&opts);
    }
    if (r < 0) {
      // A separate CUDA context or D3D12 device would make the surfaces unreadable from our kernels; use software
      // instead.
      char e[128];
      av_strerror(r, e, sizeof(e));
      LogF("decoder: %s device unavailable (%s)", hw.name, e);
      avcodec_free_context(&ctx_);
      return false;
    }
    hwName_ = hw.name;
    ctx_->opaque = reinterpret_cast<void*>(intptr_t(hw.format));
    ctx_->hw_device_ctx = av_buffer_ref(hwDevice_);
    ctx_->get_format = GetHwFormat;
    ctx_->extra_hw_frames = 2;
    ctx_->thread_count = 1;
  } else {
    ctx_->thread_count = 4;
    ctx_->thread_type = FF_THREAD_SLICE;  // frame threading would add latency
  }
  if (avcodec_open2(ctx_, codec, nullptr) < 0) {
    avcodec_free_context(&ctx_);
    if (hwDevice_) av_buffer_unref(&hwDevice_);
    return false;
  }
  hw_ = useHw;
  LogF("decoder: opened %s", useHw ? hwName_ : "software");
  return true;
}

bool VideoDecoder::Decode(const uint8_t* data, size_t len, GpuImage& out) {
  if (!ctx_) return false;
  pkt_->data = const_cast<uint8_t*>(data);
  pkt_->size = int(len);
  int r = avcodec_send_packet(ctx_, pkt_);
  av_packet_unref(pkt_);
  if (r < 0 && r != AVERROR(EAGAIN)) {
    if (++errorsInRow_ % 30 == 1) LogF("decoder: send_packet error %d", r);
  }
  bool got = false;
  for (;;) {
    r = avcodec_receive_frame(ctx_, frame_);
    if (r < 0) break;
    errorsInRow_ = 0;
    got = ConvertFrame(frame_, out) || got;
    av_frame_unref(frame_);
  }
  return got;
}

bool VideoDecoder::ConvertFrame(AVFrame* f, GpuImage& out) {
  int w = f->width, h = f->height;
  if (!out.Alloc(w, h)) return false;
  ColorParams cp;
  cp.fullRange = f->color_range == AVCOL_RANGE_JPEG;
  switch (f->colorspace) {
    case AVCOL_SPC_BT470BG: case AVCOL_SPC_SMPTE170M: case AVCOL_SPC_FCC: cp.bt709 = false; break;
    case AVCOL_SPC_BT709: cp.bt709 = true; break;
    default: cp.bt709 = h >= 720; break;
  }
  bool jpegRange = f->format == AV_PIX_FMT_YUVJ420P || f->format == AV_PIX_FMT_YUVJ422P;
  if (jpegRange) cp.fullRange = true;
  if (codec_ == Codec::Mjpeg && f->colorspace == AVCOL_SPC_UNSPECIFIED) cp.bt709 = false;  // JFIF is BT.601
  if (forceFull_ >= 0) cp.fullRange = forceFull_ != 0;
  if (force709_ >= 0) cp.bt709 = force709_ != 0;

#if !defined(VIDBOX_GPU_CUDA)
  if (f->format == AV_PIX_FMT_VIDEOTOOLBOX) {
    // VideoToolbox: bring the (unified-memory) surface into a CPU frame, then take the software path below.
    if (!swFrame_) swFrame_ = av_frame_alloc();
    av_frame_unref(swFrame_);
    if (av_hwframe_transfer_data(swFrame_, f, 0) < 0) {
      static bool warned = false;
      if (!warned) { LogF("decoder: could not read a VideoToolbox frame"); warned = true; }
      return false;
    }
    swFrame_->color_range = f->color_range;
    swFrame_->colorspace = f->colorspace;
    f = swFrame_;
  }
#else
  if (f->format == AV_PIX_FMT_CUDA) {
    AVHWFramesContext* fc = reinterpret_cast<AVHWFramesContext*>(f->hw_frames_ctx->data);
    if (fc->sw_format != AV_PIX_FMT_NV12) {
      static bool warned = false;
      if (!warned) { LogF("decoder: unsupported CUDA sw_format %s", av_get_pix_fmt_name(fc->sw_format)); warned = true; }
      return false;
    }
    LaunchNv12ToRgba(f->data[0], f->linesize[0], f->data[1], f->linesize[1], out, cp, stream_);
    // The surface goes back to FFmpeg's pool after this returns, so finish reading it now.
    gpu::Sync(stream_);
    return true;
  }
#endif
#if defined(VIDBOX_GPU_D3D12)
  if (f->format == AV_PIX_FMT_D3D12) {
    AVHWFramesContext* fc = reinterpret_cast<AVHWFramesContext*>(f->hw_frames_ctx->data);
    if (fc->sw_format != AV_PIX_FMT_NV12) {
      static bool warned = false;
      if (!warned) { LogF("decoder: unsupported D3D12 sw_format %s", av_get_pix_fmt_name(fc->sw_format)); warned = true; }
      return false;
    }
    // The decoder signals the frame's fence when its picture is written (and leaves it in COMMON). Copy both planes
    // into a buffer on our stream after that, then convert.
    auto* df = reinterpret_cast<AVD3D12VAFrame*>(f->data[0]);
    gpu_d3d12::Nv12Layout lay = gpu_d3d12::Nv12LayoutOf(df->texture);
    if (!lay.bytes) return false;
    if (stageSize_ < lay.bytes) {
      if (stage_) gpu::Free(stage_);
      stage_ = static_cast<uint8_t*>(gpu::Alloc(lay.bytes));
      if (!stage_) { stageSize_ = 0; return false; }
      stageSize_ = lay.bytes;
    }
    unsigned slice = (df->flags & AV_D3D12VA_FRAME_FLAG_TEXTURE_ARRAY) ? unsigned(df->subresource_index) : 0;
    if (!gpu_d3d12::Wait(stream_, df->sync_ctx.fence, df->sync_ctx.fence_value) ||
        !gpu_d3d12::CopyNv12ToBuffer(df->texture, slice, stage_, stream_)) {
      static bool warned = false;
      if (!warned) { LogF("decoder: could not read a D3D12VA frame"); warned = true; }
      return false;
    }
    LaunchNv12ToRgba(stage_, int(lay.yPitch), stage_ + lay.uvOffset, int(lay.uvPitch), out, cp, stream_);
    // The texture goes back to FFmpeg's pool after this returns, so finish reading it now.
    gpu::Sync(stream_);
    return true;
  }
#endif

  // Software frame: upload planes, then convert on the GPU.
  if (f->format == AV_PIX_FMT_YUV422P || f->format == AV_PIX_FMT_YUVJ422P) {
    int cw = (w + 1) / 2;
    size_t ySize = size_t(w) * h, cSize = size_t(cw) * h;
    size_t need = ySize + cSize * 2;
    if (stageSize_ < need) {
      if (stage_) gpu::Free(stage_);
      stage_ = static_cast<uint8_t*>(gpu::Alloc(need));
      if (!stage_) { stageSize_ = 0; return false; }
      stageSize_ = need;
    }
    uint8_t* dy = stage_;
    uint8_t* du = stage_ + ySize;
    uint8_t* dv = du + cSize;
    gpu::Copy2D(dy, w, f->data[0], f->linesize[0], w, h, gpu::Copy::HostToDevice, stream_);
    gpu::Copy2D(du, cw, f->data[1], f->linesize[1], cw, h, gpu::Copy::HostToDevice, stream_);
    gpu::Copy2D(dv, cw, f->data[2], f->linesize[2], cw, h, gpu::Copy::HostToDevice, stream_);
    LaunchI422ToRgba(dy, w, du, cw, dv, cw, out, cp, stream_);
    gpu::Sync(stream_);
    return true;
  }
  if (f->format == AV_PIX_FMT_YUV420P || f->format == AV_PIX_FMT_YUVJ420P || f->format == AV_PIX_FMT_NV12) {
    bool nv12 = f->format == AV_PIX_FMT_NV12;
    int cw = (w + 1) / 2, ch = (h + 1) / 2;
    size_t ySize = size_t(w) * h;
    size_t cSize = nv12 ? size_t(cw) * 2 * ch : size_t(cw) * ch;
    size_t need = ySize + cSize * (nv12 ? 1 : 2);
    if (stageSize_ < need) {
      if (stage_) gpu::Free(stage_);
      stage_ = static_cast<uint8_t*>(gpu::Alloc(need));
      if (!stage_) { stageSize_ = 0; return false; }
      stageSize_ = need;
    }
    uint8_t* dy = stage_;
    uint8_t* d1 = stage_ + ySize;
    gpu::Copy2D(dy, w, f->data[0], f->linesize[0], w, h, gpu::Copy::HostToDevice, stream_);
    if (nv12) {
      gpu::Copy2D(d1, cw * 2, f->data[1], f->linesize[1], cw * 2, ch, gpu::Copy::HostToDevice, stream_);
      LaunchNv12ToRgba(dy, w, d1, cw * 2, out, cp, stream_);
    } else {
      uint8_t* d2 = d1 + cSize;
      gpu::Copy2D(d1, cw, f->data[1], f->linesize[1], cw, ch, gpu::Copy::HostToDevice, stream_);
      gpu::Copy2D(d2, cw, f->data[2], f->linesize[2], cw, ch, gpu::Copy::HostToDevice, stream_);
      LaunchI420ToRgba(dy, w, d1, cw, d2, cw, out, cp, stream_);
    }
    gpu::Sync(stream_);
    return true;
  }
  static bool warned = false;
  if (!warned) { LogF("decoder: unsupported pixel format %s", av_get_pix_fmt_name(AVPixelFormat(f->format))); warned = true; }
  return false;
}
