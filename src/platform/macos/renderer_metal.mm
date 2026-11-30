// renderer.h on Metal (macOS): draws into the host's CAMetalLayer.
//
// UploadVideo blits the pipeline's image (a shared MTLBuffer, gpu_metal.mm) into a private texture on the
// caller's stream; DrawVideo scales it with the same Catmull-Rom filter as the other renderers. Pacing:
// nextDrawable blocks until a drawable is free and presentation follows the display, so the engine loop runs
// once per refresh.
#include "renderer.h"
#include "common.h"
#include "host.h"
#include "gpu_metal.h"

#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>

#include <algorithm>
#include <cmath>

namespace {

const char* kShader = R"MSL(
#include <metal_stdlib>
using namespace metal;

struct V { float4 pos [[position]]; float2 uv; };

vertex V vs(uint id [[vertex_id]]) {
  V o;
  o.uv = float2(float((id << 1) & 2), float(id & 2));
  o.pos = float4(o.uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
  return o;
}

struct Scale { float2 srcSize; float2 k; };

float CatmullRom(float x) {
  x = abs(x);
  if (x < 1.0) return (1.5 * x - 2.5) * x * x + 1.0;
  if (x < 2.0) return ((-0.5 * x + 2.5) * x - 4.0) * x + 2.0;
  return 0.0;
}

fragment float4 ps(V in [[stage_in]], texture2d<float, access::read> tex [[texture(0)]],
                   constant Scale& s [[buffer(0)]]) {
  float2 p = in.uv * s.srcSize - 0.5;
  float2 r = 2.0 / s.k;
  int2 lo = int2(floor(p - r)) + 1, hi = int2(ceil(p + r)) - 1;
  int2 last = int2(s.srcSize) - 1;
  float3 acc = float3(0.0);
  float wsum = 0.0;
  for (int y = lo.y; y <= hi.y; ++y) {
    float wy = CatmullRom((float(y) - p.y) * s.k.y);
    if (wy == 0.0) continue;
    uint sy = uint(clamp(y, 0, last.y));
    for (int x = lo.x; x <= hi.x; ++x) {
      float w = CatmullRom((float(x) - p.x) * s.k.x) * wy;
      acc += tex.read(uint2(uint(clamp(x, 0, last.x)), sy)).rgb * w;
      wsum += w;
    }
  }
  return float4(clamp(acc / wsum, 0.0, 1.0), 1.0);
}
)MSL";

}  // namespace

struct Renderer::Impl {
  VideoHost* host = nullptr;
  CAMetalLayer* layer = nil;
  id<MTLDevice> device = nil;
  id<MTLCommandQueue> queue = nil;
  id<MTLRenderPipelineState> pipeline = nil;
  id<MTLTexture> video = nil;
  id<CAMetalDrawable> drawable = nil;
  id<MTLCommandBuffer> cb = nil;
  id<MTLCommandBuffer> lastCb = nil;  // the previous frame, which may still read the video texture
  id<MTLRenderCommandEncoder> enc = nil;
  int winW = 0, winH = 0;
  bool vsync = true;
};

Renderer::Renderer() : impl_(std::make_unique<Impl>()) {}
Renderer::~Renderer() { Shutdown(); }

bool Renderer::Init(VideoHost* host, std::string* err) {
  Impl& m = *impl_;
  m.host = host;
  m.layer = (__bridge CAMetalLayer*)host->NativeView();
  m.device = gpu_metal::Device();
  if (!m.layer || !m.device) { if (err) *err = "Metal is not available on this Mac"; return false; }
  m.layer.device = m.device;
  m.layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
  m.layer.framebufferOnly = YES;
  m.layer.maximumDrawableCount = 2;  // at most one frame queued behind the one on screen
  m.layer.displaySyncEnabled = YES;
  m.queue = [m.device newCommandQueue];

  NSError* e = nil;
  id<MTLLibrary> lib = [m.device newLibraryWithSource:[NSString stringWithUTF8String:kShader]
                                              options:[MTLCompileOptions new]
                                                error:&e];
  if (!lib) {
    if (err) *err = std::string("Video shader failed: ") + (e ? e.localizedDescription.UTF8String : "?");
    return false;
  }
  MTLRenderPipelineDescriptor* pd = [MTLRenderPipelineDescriptor new];
  pd.vertexFunction = [lib newFunctionWithName:@"vs"];
  pd.fragmentFunction = [lib newFunctionWithName:@"ps"];
  pd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
  m.pipeline = [m.device newRenderPipelineStateWithDescriptor:pd error:&e];
  if (!m.pipeline) {
    if (err) *err = std::string("Video pipeline failed: ") + (e ? e.localizedDescription.UTF8String : "?");
    return false;
  }
  adapterName_ = m.device.name.UTF8String;
  gpuDevice_ = 0;
  tearing_ = true;  // displaySyncEnabled = NO presents immediately
  LogF("renderer: Metal on %s", adapterName_.c_str());
  return true;
}

void Renderer::Shutdown() {
  Impl& m = *impl_;
  if (m.queue) {
    id<MTLCommandBuffer> cb = [m.queue commandBuffer];
    [cb commit];
    [cb waitUntilCompleted];
  }
  m.enc = nil;
  m.cb = nil;
  m.lastCb = nil;
  m.drawable = nil;
  m.video = nil;
  m.pipeline = nil;
  m.queue = nil;
  m.layer = nil;
  hasVideo_ = false;
  videoW_ = videoH_ = 0;
}

void Renderer::Resize(int w, int h) {
  impl_->winW = w;
  impl_->winH = h;
}

void* Renderer::FrameWaitHandle() const { return nullptr; }

void Renderer::BeginFrame(float r, float g, float b) {
  Impl& m = *impl_;
  m.enc = nil;
  m.cb = nil;
  @autoreleasepool {
    m.drawable = [m.layer nextDrawable];  // blocks until one is free (this is the frame pacing)
  }
  if (!m.drawable) return;
  MTLRenderPassDescriptor* rp = [MTLRenderPassDescriptor renderPassDescriptor];
  rp.colorAttachments[0].texture = m.drawable.texture;
  rp.colorAttachments[0].loadAction = MTLLoadActionClear;
  rp.colorAttachments[0].storeAction = MTLStoreActionStore;
  rp.colorAttachments[0].clearColor = MTLClearColorMake(r, g, b, 1.0);
  m.cb = [m.queue commandBuffer];
  m.enc = [m.cb renderCommandEncoderWithDescriptor:rp];
}

Renderer::PresentResult Renderer::Present(bool vsync) {
  Impl& m = *impl_;
  if (vsync != m.vsync) {
    m.layer.displaySyncEnabled = vsync;
    m.vsync = vsync;
  }
  if (!m.drawable || !m.cb) return PresentResult::Occluded;
  [m.enc endEncoding];
  [m.cb presentDrawable:m.drawable];
  [m.cb commit];
  m.lastCb = m.cb;
  m.enc = nil;
  m.cb = nil;
  m.drawable = nil;
  return PresentResult::Ok;
}

bool Renderer::UploadVideo(const GpuImage& img, GpuStream stream) {
  Impl& m = *impl_;
  if (!img.Valid() || !stream) return false;
  id<MTLBuffer> src;
  NSUInteger off = 0;
  if (!gpu_metal::Resolve(img.ptr, &src, &off)) return false;
  if (!m.video || videoW_ != img.width || videoH_ != img.height) {
    MTLTextureDescriptor* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                  width:NSUInteger(img.width)
                                                                                 height:NSUInteger(img.height)
                                                                              mipmapped:NO];
    td.usage = MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModePrivate;
    m.video = [m.device newTextureWithDescriptor:td];
    if (!m.video) return false;
    videoW_ = img.width;
    videoH_ = img.height;
  }
  if (m.lastCb) {
    [m.lastCb waitUntilCompleted];  // don't overwrite the texture while the last frame is still drawn from it
    m.lastCb = nil;
  }
  id<MTLCommandBuffer> cb = [stream->queue commandBuffer];
  id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
  [blit copyFromBuffer:src
             sourceOffset:off
        sourceBytesPerRow:img.pitch
      sourceBytesPerImage:img.pitch * NSUInteger(img.height)
               sourceSize:MTLSizeMake(NSUInteger(img.width), NSUInteger(img.height), 1)
                toTexture:m.video
         destinationSlice:0
         destinationLevel:0
        destinationOrigin:MTLOriginMake(0, 0, 0)];
  [blit endEncoding];
  gpu_metal::Commit(stream, cb);
  hasVideo_ = true;
  return true;
}

void Renderer::DrawVideo(float x0, float y0, float x1, float y1) {
  Impl& m = *impl_;
  x0 = std::round(x0); y0 = std::round(y0); x1 = std::round(x1); y1 = std::round(y1);
  if (!m.enc || !hasVideo_ || !m.video || x1 <= x0 || y1 <= y0 || videoW_ <= 0 || videoH_ <= 0) return;
  MTLViewport vp = {double(x0), double(y0), double(x1 - x0), double(y1 - y0), 0.0, 1.0};
  [m.enc setViewport:vp];
  [m.enc setRenderPipelineState:m.pipeline];
  [m.enc setFragmentTexture:m.video atIndex:0];
  float scale[4] = {float(videoW_), float(videoH_), std::clamp((x1 - x0) / videoW_, 0.125f, 1.0f),
                    std::clamp((y1 - y0) / videoH_, 0.125f, 1.0f)};
  [m.enc setFragmentBytes:scale length:sizeof(scale) atIndex:0];
  [m.enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
}

double Renderer::RefreshRate() {
  double hz = impl_->host ? impl_->host->DisplayRefreshHz() : 0;
  if (hz > 1) refreshHz_ = hz;
  return refreshHz_;
}
