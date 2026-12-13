// gpu.h and the kernels.h kernels on Metal (macOS).
//
// Device memory is shared-storage MTLBuffer memory: on Apple silicon (and for this use on Intel Macs) the CPU and
// GPU see the same bytes, so a "device pointer" is the buffer's contents address and host copies are memcpy
// once the stream is idle. Kernels are the CUDA ones (kernels.cu) translated to Metal compute; each pointer
// argument is passed as its buffer plus a byte offset, so any offset works.
#include "gpu_metal.h"

#include "common.h"
#include "gpu/kernels.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <map>

namespace {

std::mutex g_allocMu;
std::map<uintptr_t, id<MTLBuffer>> g_allocs;  // by contents address

struct Coeffs { float yScale, yOff, rv, gu, gv, bu, cScale; };

Coeffs MakeCoeffs(ColorParams cp) {
  Coeffs c;
  if (cp.fullRange) { c.yScale = 1.0f; c.yOff = 0.0f; c.cScale = 1.0f; }
  else { c.yScale = 255.0f / 219.0f; c.yOff = 16.0f; c.cScale = 255.0f / 224.0f; }
  if (cp.bt709) { c.rv = 1.5748f; c.gu = -0.1873f; c.gv = -0.4681f; c.bu = 1.8556f; }
  else { c.rv = 1.402f; c.gu = -0.344136f; c.gv = -0.714136f; c.bu = 1.772f; }
  return c;
}

// Parameter blocks: 4-byte fields only, so the C++ and Metal layouts are identical.
struct Yuv420Params {
  uint32_t yOff, uOff, vOff, outOff;
  int32_t yPitch, uPitch, vPitch, outPitch;
  int32_t step, cw, ch, w, h;
  Coeffs c;
};
struct I422Params {
  uint32_t yOff, uOff, vOff, outOff;
  int32_t yPitch, uPitch, vPitch, outPitch;
  int32_t w, h;
  Coeffs c;
};
struct Packed422Params {
  uint32_t srcOff, outOff;
  int32_t pitch, outPitch, yO, uO, vO, w, h;
  Coeffs c;
};
struct BgraParams {
  uint32_t srcOff, outOff;
  int32_t pitch, outPitch, bottomUp, w, h;
};
struct DiffParams {
  uint32_t aOff, bOff;
  int32_t aPitch, bPitch, sw, sh, step;
};
struct WidenParams {
  uint32_t outOff;
};

const char* kShaders = R"MSL(
#include <metal_stdlib>
using namespace metal;

struct Coeffs { float yScale, yOff, rv, gu, gv, bu, cScale; };
struct Yuv420Params { uint yOff, uOff, vOff, outOff; int yPitch, uPitch, vPitch, outPitch; int step, cw, ch, w, h; Coeffs c; };
struct I422Params { uint yOff, uOff, vOff, outOff; int yPitch, uPitch, vPitch, outPitch; int w, h; Coeffs c; };
struct Packed422Params { uint srcOff, outOff; int pitch, outPitch, yO, uO, vO, w, h; Coeffs c; };
struct BgraParams { uint srcOff, outOff; int pitch, outPitch, bottomUp, w, h; };
struct DiffParams { uint aOff, bOff; int aPitch, bPitch, sw, sh, step; };
struct WidenParams { uint outOff; };

inline void Store(device uchar* o, float y, float u, float v, constant Coeffs& c) {
  float Y = (y - c.yOff) * c.yScale;
  float U = (u - 128.0f) * c.cScale;
  float V = (v - 128.0f) * c.cScale;
  o[0] = uchar(clamp(Y + c.rv * V, 0.0f, 255.0f) + 0.5f);
  o[1] = uchar(clamp(Y + c.gu * U + c.gv * V, 0.0f, 255.0f) + 0.5f);
  o[2] = uchar(clamp(Y + c.bu * U, 0.0f, 255.0f) + 0.5f);
  o[3] = 255;
}

inline float2 C420(device const uchar* ub, device const uchar* vb, constant Yuv420Params& p, int x, int y) {
  x = clamp(x, 0, p.cw - 1);
  y = clamp(y, 0, p.ch - 1);
  return float2(ub[p.uOff + y * p.uPitch + x * p.step], vb[p.vOff + y * p.vPitch + x * p.step]);
}

// One thread per chroma sample (2x2 pixels), chroma interpolated at the MPEG-2 sample positions (as kernels.cu).
kernel void yuv420(device const uchar* yb [[buffer(0)]], device const uchar* ub [[buffer(1)]],
                   device const uchar* vb [[buffer(2)]], device uchar* out [[buffer(3)]],
                   constant Yuv420Params& p [[buffer(4)]], uint2 gid [[thread_position_in_grid]]) {
  int cx = int(gid.x), cy = int(gid.y);
  int x = cx * 2, yy = cy * 2;
  if (x >= p.w || yy >= p.h) return;
  float2 up = C420(ub, vb, p, cx, cy - 1), upR = C420(ub, vb, p, cx + 1, cy - 1);
  float2 mid = C420(ub, vb, p, cx, cy), midR = C420(ub, vb, p, cx + 1, cy);
  float2 dn = C420(ub, vb, p, cx, cy + 1), dnR = C420(ub, vb, p, cx + 1, cy + 1);
  float2 rowL[2] = {mix(mid, up, 0.25f), mix(mid, dn, 0.25f)};
  float2 rowR[2] = {mix(midR, upR, 0.25f), mix(midR, dnR, 0.25f)};
  for (int dy = 0; dy < 2; ++dy) {
    int row = yy + dy;
    if (row >= p.h) break;
    device uchar* o = out + p.outOff + row * p.outPitch + x * 4;
    float2 even = rowL[dy], odd = mix(rowL[dy], rowR[dy], 0.5f);
    Store(o, yb[p.yOff + row * p.yPitch + x], even.x, even.y, p.c);
    if (x + 1 < p.w) Store(o + 4, yb[p.yOff + row * p.yPitch + x + 1], odd.x, odd.y, p.c);
  }
}

kernel void i422(device const uchar* yb [[buffer(0)]], device const uchar* ub [[buffer(1)]],
                 device const uchar* vb [[buffer(2)]], device uchar* out [[buffer(3)]],
                 constant I422Params& p [[buffer(4)]], uint2 gid [[thread_position_in_grid]]) {
  int cx = int(gid.x), row = int(gid.y);
  int x = cx * 2;
  if (x >= p.w || row >= p.h) return;
  int nx = min(cx + 1, (p.w + 1) / 2 - 1);
  float u = ub[p.uOff + row * p.uPitch + cx], v = vb[p.vOff + row * p.vPitch + cx];
  float u1 = 0.5f * (u + ub[p.uOff + row * p.uPitch + nx]), v1 = 0.5f * (v + vb[p.vOff + row * p.vPitch + nx]);
  device uchar* o = out + p.outOff + row * p.outPitch + x * 4;
  Store(o, yb[p.yOff + row * p.yPitch + x], u, v, p.c);
  if (x + 1 < p.w) Store(o + 4, yb[p.yOff + row * p.yPitch + x + 1], u1, v1, p.c);
}

kernel void packed422(device const uchar* src [[buffer(0)]], device uchar* out [[buffer(1)]],
                      constant Packed422Params& p [[buffer(2)]], uint2 gid [[thread_position_in_grid]]) {
  int cx = int(gid.x), row = int(gid.y);
  int x = cx * 2;
  if (x >= p.w || row >= p.h) return;
  device const uchar* m = src + p.srcOff + row * p.pitch + cx * 4;
  device const uchar* n = (cx + 1) * 2 < p.w ? m + 4 : m;
  float u = m[p.uO], v = m[p.vO];
  float u1 = 0.5f * (u + n[p.uO]), v1 = 0.5f * (v + n[p.vO]);
  device uchar* o = out + p.outOff + row * p.outPitch + x * 4;
  Store(o, m[p.yO], u, v, p.c);
  if (x + 1 < p.w) Store(o + 4, m[p.yO + 2], u1, v1, p.c);
}

kernel void bgra(device const uchar* src [[buffer(0)]], device uchar* out [[buffer(1)]],
                 constant BgraParams& p [[buffer(2)]], uint2 gid [[thread_position_in_grid]]) {
  int x = int(gid.x), row = int(gid.y);
  if (x >= p.w || row >= p.h) return;
  int srow = p.bottomUp ? p.h - 1 - row : row;
  device const uchar* s = src + p.srcOff + srow * p.pitch + x * 4;
  device uchar* o = out + p.outOff + row * p.outPitch + x * 4;
  o[0] = s[2]; o[1] = s[1]; o[2] = s[0]; o[3] = 255;
}

// Sum of |luma difference| and count of big differences on a sparse grid (32-bit atomics; widened below).
kernel void diff(device const uchar* a [[buffer(0)]], device const uchar* b [[buffer(1)]],
                 device atomic_uint* acc [[buffer(2)]], constant DiffParams& p [[buffer(3)]],
                 uint2 gid [[thread_position_in_grid]]) {
  int sx = int(gid.x), sy = int(gid.y);
  if (sx >= p.sw || sy >= p.sh) return;
  int x = sx * p.step, y = sy * p.step;
  device const uchar* pa = a + p.aOff + y * p.aPitch + x * 4;
  device const uchar* pb = b + p.bOff + y * p.bPitch + x * 4;
  int la = (pa[0] * 77 + pa[1] * 150 + pa[2] * 29) >> 8;
  int lb = (pb[0] * 77 + pb[1] * 150 + pb[2] * 29) >> 8;
  uint d = uint(abs(la - lb));
  if (d) atomic_fetch_add_explicit(&acc[0], d, memory_order_relaxed);
  if (d > 12) atomic_fetch_add_explicit(&acc[1], 1u, memory_order_relaxed);
}

kernel void widen(device const uint* acc [[buffer(0)]], device uchar* out [[buffer(1)]],
                  constant WidenParams& p [[buffer(2)]], uint gid [[thread_position_in_grid]]) {
  if (gid != 0) return;
  ulong v[2] = {ulong(acc[0]), ulong(acc[1])};
  device uchar* o = out + p.outOff;
  for (int i = 0; i < 16; ++i) o[i] = uchar((v[i / 8] >> (8 * (i % 8))) & 255);
}
)MSL";

struct Pipelines {
  id<MTLComputePipelineState> yuv420, i422, packed422, bgra, diff, widen;
  id<MTLBuffer> diffAcc;  // 2 x uint32 scratch
  bool ok = false;
};

Pipelines& Kernels() {
  static Pipelines p;
  static std::once_flag once;
  std::call_once(once, [] {
    id<MTLDevice> dev = gpu_metal::Device();
    if (!dev) return;
    NSError* err = nil;
    MTLCompileOptions* opts = [MTLCompileOptions new];
    id<MTLLibrary> lib = [dev newLibraryWithSource:[NSString stringWithUTF8String:kShaders] options:opts error:&err];
    if (!lib) {
      LogF("metal: kernel compile failed: %s", err ? err.localizedDescription.UTF8String : "?");
      return;
    }
    auto make = [&](const char* name) -> id<MTLComputePipelineState> {
      id<MTLFunction> f = [lib newFunctionWithName:[NSString stringWithUTF8String:name]];
      NSError* e = nil;
      id<MTLComputePipelineState> ps = f ? [dev newComputePipelineStateWithFunction:f error:&e] : nil;
      if (!ps) LogF("metal: pipeline %s failed: %s", name, e ? e.localizedDescription.UTF8String : "missing");
      return ps;
    };
    p.yuv420 = make("yuv420");
    p.i422 = make("i422");
    p.packed422 = make("packed422");
    p.bgra = make("bgra");
    p.diff = make("diff");
    p.widen = make("widen");
    p.diffAcc = [dev newBufferWithLength:8 options:MTLResourceStorageModeShared];
    p.ok = p.yuv420 && p.i422 && p.packed422 && p.bgra && p.diff && p.widen && p.diffAcc;
  });
  return p;
}

// Buffer + offset for a device pointer; logs once if a pointer isn't GPU memory.
bool Arg(const void* ptr, id<MTLBuffer> __strong* buf, uint32_t* off) {
  NSUInteger o = 0;
  if (!gpu_metal::Resolve(ptr, buf, &o)) {
    static bool warned = false;
    if (!warned) { warned = true; LogF("metal: kernel argument is not GPU memory"); }
    return false;
  }
  *off = uint32_t(o);
  return true;
}

void Dispatch2D(GpuStream s, id<MTLComputePipelineState> ps, int gw, int gh,
                void (^bind)(id<MTLComputeCommandEncoder>)) {
  if (!s || !ps || gw <= 0 || gh <= 0) return;
  id<MTLCommandBuffer> cb = [s->queue commandBuffer];
  id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
  [enc setComputePipelineState:ps];
  bind(enc);
  MTLSize tg = MTLSizeMake(16, 16, 1);
  MTLSize groups = MTLSizeMake(NSUInteger((gw + 15) / 16), NSUInteger((gh + 15) / 16), 1);
  [enc dispatchThreadgroups:groups threadsPerThreadgroup:tg];
  [enc endEncoding];
  gpu_metal::Commit(s, cb);
}

}  // namespace

// ------------------------------------------------------------------ gpu_metal

namespace gpu_metal {

id<MTLDevice> Device() {
  static id<MTLDevice> dev = [] {
    id<MTLDevice> d = MTLCreateSystemDefaultDevice();
    if (d) LogF("metal: %s, unified memory %d", d.name.UTF8String, int(d.hasUnifiedMemory));
    else LogF("metal: no Metal device");
    return d;
  }();
  return dev;
}

bool Resolve(const void* p, id<MTLBuffer> __strong* buffer, NSUInteger* offset) {
  uintptr_t a = reinterpret_cast<uintptr_t>(p);
  std::lock_guard<std::mutex> l(g_allocMu);
  auto it = g_allocs.upper_bound(a);
  if (it == g_allocs.begin()) return false;
  --it;
  if (a >= it->first + it->second.length) return false;
  *buffer = it->second;
  *offset = NSUInteger(a - it->first);
  return true;
}

void Commit(GpuStream s, id<MTLCommandBuffer> cb) {
  std::lock_guard<std::mutex> l(s->mu);
  [cb commit];
  s->last = cb;
}

}  // namespace gpu_metal

// ------------------------------------------------------------------ gpu.h

namespace gpu {

Backend ActiveBackend() { return Backend::Metal; }
const char* BackendName() { return "metal"; }

bool SetDevice(int) { return gpu_metal::Device() != nil; }

GpuStream CreateStream() {
  id<MTLDevice> dev = gpu_metal::Device();
  if (!dev) return nullptr;
  auto* q = new GpuQueue();
  q->queue = [dev newCommandQueue];
  return q;
}

void DestroyStream(GpuStream s) {
  if (!s) return;
  Sync(s);
  delete s;
}

bool Sync(GpuStream s) {
  if (!s) return true;
  id<MTLCommandBuffer> last;
  {
    std::lock_guard<std::mutex> l(s->mu);
    last = s->last;
    s->last = nil;
  }
  if (!last) return true;
  [last waitUntilCompleted];
  return last.status != MTLCommandBufferStatusError;
}

void* Alloc(size_t bytes) {
  id<MTLDevice> dev = gpu_metal::Device();
  if (!dev) return nullptr;
  id<MTLBuffer> b = [dev newBufferWithLength:std::max<size_t>(bytes, 16) options:MTLResourceStorageModeShared];
  if (!b) return nullptr;
  void* p = b.contents;
  std::lock_guard<std::mutex> l(g_allocMu);
  g_allocs[reinterpret_cast<uintptr_t>(p)] = b;
  return p;
}

bool AllocPitch(void** ptr, size_t* pitch, size_t rowBytes, size_t rows) {
  size_t p = (rowBytes + 255) & ~size_t(255);  // linear textures need 256-byte row alignment on some GPUs
  void* mem = Alloc(p * rows);
  if (!mem) { *ptr = nullptr; return false; }
  *ptr = mem;
  *pitch = p;
  return true;
}

void Free(void* ptr) {
  if (!ptr) return;
  std::lock_guard<std::mutex> l(g_allocMu);
  g_allocs.erase(reinterpret_cast<uintptr_t>(ptr));
}

void* AllocHost(size_t bytes) { return malloc(bytes); }
void FreeHost(void* ptr) { free(ptr); }

// Unified memory: wait for the stream so the GPU is done with (or done writing) the bytes, then copy on the CPU.
bool Copy1D(void* dst, const void* src, size_t bytes, Copy, GpuStream s) {
  Sync(s);
  memcpy(dst, src, bytes);
  return true;
}

bool Copy2D(void* dst, size_t dstPitch, const void* src, size_t srcPitch, size_t rowBytes, size_t rows, Copy,
            GpuStream s) {
  Sync(s);
  auto* d = static_cast<uint8_t*>(dst);
  auto* p = static_cast<const uint8_t*>(src);
  if (dstPitch == srcPitch && dstPitch == rowBytes) {
    memcpy(d, p, rowBytes * rows);
  } else {
    for (size_t r = 0; r < rows; ++r) memcpy(d + r * dstPitch, p + r * srcPitch, rowBytes);
  }
  return true;
}

bool Memset1D(void* dst, int value, size_t bytes, GpuStream s) {
  Sync(s);
  memset(dst, value, bytes);
  return true;
}

bool Memset2D(void* dst, size_t pitch, int value, size_t rowBytes, size_t rows, GpuStream s) {
  Sync(s);
  auto* d = static_cast<uint8_t*>(dst);
  for (size_t r = 0; r < rows; ++r) memset(d + r * pitch, value, rowBytes);
  return true;
}

}  // namespace gpu

// ------------------------------------------------------------------ kernels.h

void LaunchNv12ToRgba(const uint8_t* y, int yPitch, const uint8_t* uv, int uvPitch, GpuImage& out, ColorParams cp,
                      GpuStream s) {
  Pipelines& k = Kernels();
  id<MTLBuffer> yb, ub, ob;
  Yuv420Params p{};
  if (!k.ok || !Arg(y, &yb, &p.yOff) || !Arg(uv, &ub, &p.uOff) || !Arg(out.ptr, &ob, &p.outOff)) return;
  p.vOff = p.uOff + 1;
  p.yPitch = yPitch;
  p.uPitch = p.vPitch = uvPitch;
  p.outPitch = int32_t(out.pitch);
  p.step = 2;
  p.cw = (out.width + 1) / 2;
  p.ch = (out.height + 1) / 2;
  p.w = out.width;
  p.h = out.height;
  p.c = MakeCoeffs(cp);
  Dispatch2D(s, k.yuv420, p.cw, p.ch, ^(id<MTLComputeCommandEncoder> e) {
    [e setBuffer:yb offset:0 atIndex:0];
    [e setBuffer:ub offset:0 atIndex:1];
    [e setBuffer:ub offset:0 atIndex:2];
    [e setBuffer:ob offset:0 atIndex:3];
    [e setBytes:&p length:sizeof(p) atIndex:4];
  });
}

void LaunchI420ToRgba(const uint8_t* y, int yPitch, const uint8_t* u, int uPitch, const uint8_t* v, int vPitch,
                      GpuImage& out, ColorParams cp, GpuStream s) {
  Pipelines& k = Kernels();
  id<MTLBuffer> yb, ub, vb, ob;
  Yuv420Params p{};
  if (!k.ok || !Arg(y, &yb, &p.yOff) || !Arg(u, &ub, &p.uOff) || !Arg(v, &vb, &p.vOff) ||
      !Arg(out.ptr, &ob, &p.outOff))
    return;
  p.yPitch = yPitch;
  p.uPitch = uPitch;
  p.vPitch = vPitch;
  p.outPitch = int32_t(out.pitch);
  p.step = 1;
  p.cw = (out.width + 1) / 2;
  p.ch = (out.height + 1) / 2;
  p.w = out.width;
  p.h = out.height;
  p.c = MakeCoeffs(cp);
  Dispatch2D(s, k.yuv420, p.cw, p.ch, ^(id<MTLComputeCommandEncoder> e) {
    [e setBuffer:yb offset:0 atIndex:0];
    [e setBuffer:ub offset:0 atIndex:1];
    [e setBuffer:vb offset:0 atIndex:2];
    [e setBuffer:ob offset:0 atIndex:3];
    [e setBytes:&p length:sizeof(p) atIndex:4];
  });
}

void LaunchI422ToRgba(const uint8_t* y, int yPitch, const uint8_t* u, int uPitch, const uint8_t* v, int vPitch,
                      GpuImage& out, ColorParams cp, GpuStream s) {
  Pipelines& k = Kernels();
  id<MTLBuffer> yb, ub, vb, ob;
  I422Params p{};
  if (!k.ok || !Arg(y, &yb, &p.yOff) || !Arg(u, &ub, &p.uOff) || !Arg(v, &vb, &p.vOff) ||
      !Arg(out.ptr, &ob, &p.outOff))
    return;
  p.yPitch = yPitch;
  p.uPitch = uPitch;
  p.vPitch = vPitch;
  p.outPitch = int32_t(out.pitch);
  p.w = out.width;
  p.h = out.height;
  p.c = MakeCoeffs(cp);
  Dispatch2D(s, k.i422, (out.width + 1) / 2, out.height, ^(id<MTLComputeCommandEncoder> e) {
    [e setBuffer:yb offset:0 atIndex:0];
    [e setBuffer:ub offset:0 atIndex:1];
    [e setBuffer:vb offset:0 atIndex:2];
    [e setBuffer:ob offset:0 atIndex:3];
    [e setBytes:&p length:sizeof(p) atIndex:4];
  });
}

void LaunchPacked422ToRgba(const uint8_t* src, int pitch, bool uyvy, GpuImage& out, ColorParams cp, GpuStream s) {
  Pipelines& k = Kernels();
  id<MTLBuffer> sb, ob;
  Packed422Params p{};
  if (!k.ok || !Arg(src, &sb, &p.srcOff) || !Arg(out.ptr, &ob, &p.outOff)) return;
  p.pitch = pitch;
  p.outPitch = int32_t(out.pitch);
  // YUY2: Y0 U Y1 V    UYVY: U Y0 V Y1
  p.yO = uyvy ? 1 : 0;
  p.uO = uyvy ? 0 : 1;
  p.vO = uyvy ? 2 : 3;
  p.w = out.width;
  p.h = out.height;
  p.c = MakeCoeffs(cp);
  Dispatch2D(s, k.packed422, (out.width + 1) / 2, out.height, ^(id<MTLComputeCommandEncoder> e) {
    [e setBuffer:sb offset:0 atIndex:0];
    [e setBuffer:ob offset:0 atIndex:1];
    [e setBytes:&p length:sizeof(p) atIndex:2];
  });
}

void LaunchBgraToRgba(const uint8_t* src, int pitch, bool bottomUp, GpuImage& out, GpuStream s) {
  Pipelines& k = Kernels();
  id<MTLBuffer> sb, ob;
  BgraParams p{};
  if (!k.ok || !Arg(src, &sb, &p.srcOff) || !Arg(out.ptr, &ob, &p.outOff)) return;
  p.pitch = pitch;
  p.outPitch = int32_t(out.pitch);
  p.bottomUp = bottomUp ? 1 : 0;
  p.w = out.width;
  p.h = out.height;
  Dispatch2D(s, k.bgra, out.width, out.height, ^(id<MTLComputeCommandEncoder> e) {
    [e setBuffer:sb offset:0 atIndex:0];
    [e setBuffer:ob offset:0 atIndex:1];
    [e setBytes:&p length:sizeof(p) atIndex:2];
  });
}

static constexpr int kDiffStep = 4;  // sample every 4th pixel in x and y (as kernels.cu)

int LaunchFrameDiff(const GpuImage& a, const GpuImage& b, unsigned long long* result, GpuStream s) {
  Pipelines& k = Kernels();
  int sw = a.width / kDiffStep, sh = a.height / kDiffStep;
  id<MTLBuffer> ab, bb, rb;
  DiffParams p{};
  WidenParams wp{};
  if (!k.ok || !s || !Arg(a.ptr, &ab, &p.aOff) || !Arg(b.ptr, &bb, &p.bOff) || !Arg(result, &rb, &wp.outOff))
    return 0;
  p.aPitch = int32_t(a.pitch);
  p.bPitch = int32_t(b.pitch);
  p.sw = sw;
  p.sh = sh;
  p.step = kDiffStep;
  id<MTLBuffer> acc = k.diffAcc;
  id<MTLCommandBuffer> cb = [s->queue commandBuffer];
  id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
  [blit fillBuffer:acc range:NSMakeRange(0, 8) value:0];
  [blit endEncoding];
  id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
  [e setComputePipelineState:k.diff];
  [e setBuffer:ab offset:0 atIndex:0];
  [e setBuffer:bb offset:0 atIndex:1];
  [e setBuffer:acc offset:0 atIndex:2];
  [e setBytes:&p length:sizeof(p) atIndex:3];
  [e dispatchThreadgroups:MTLSizeMake(NSUInteger((sw + 15) / 16), NSUInteger((sh + 15) / 16), 1)
      threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];
  [e setComputePipelineState:k.widen];
  [e setBuffer:acc offset:0 atIndex:0];
  [e setBuffer:rb offset:0 atIndex:1];
  [e setBytes:&wp length:sizeof(wp) atIndex:2];
  [e dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
  [e endEncoding];
  gpu_metal::Commit(s, cb);
  return sw * sh;
}
