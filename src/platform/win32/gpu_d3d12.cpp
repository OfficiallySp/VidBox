// gpu.h and the kernels.h kernels on Direct3D 12 compute (Windows, for GPUs without CUDA: AMD, Intel).
//
// Device memory is committed D3D12 buffers in the default heap, and a device pointer is the GPU virtual address of a
// byte in one (nothing dereferences device pointers on the CPU). The kernels are kernels.cu's as HLSL compute shaders
// on raw buffers. Every buffer is bound as a root UAV at the start of its allocation and the byte offsets go in the
// root constants, as gpu_metal.mm does, so any offset works.
//
// A stream is a compute queue with one command list that collects work until the stream is synchronised (Sync,
// Wait, Signal), so a burst of copies and kernels costs one submission. Buffers decay to COMMON after each
// submission: state tracking starts over with each list, and a buffer can move to another stream (or the renderer's
// queue) once the stream that wrote it has synced, which is how the pipeline hands frames on.
// Host copies go through staging buffers owned by the stream. Host to device copies the source into upload memory at
// once (the caller may reuse its memory when Copy returns); device to host lands in the destination during Sync.
#include "gpu_d3d12.h"
#include "common.h"
#include "gpu/gpu_backends.h"

#include <windows.h>
#include <d3dcompiler.h>

#include <algorithm>
#include <cstring>
#include <map>
#include <mutex>
#include <vector>

namespace {

template <typename T>
void SafeRelease(T*& p) {
  if (p) { p->Release(); p = nullptr; }
}

UINT64 AlignUp(UINT64 v, UINT64 a) { return (v + a - 1) & ~(a - 1); }

// ------------------------------------------------------------------ kernels

// One source; each kernel is compiled with its KERNEL_* macro, which selects its root constants (b0). Buffers: the
// output in u0, inputs in u1..u3. As in kernels.cu, colours are 0..255 floats rounded at the end, so the backends
// produce the same pixels.
const char kKernelsHlsl[] = R"HLSL(
RWByteAddressBuffer out0 : register(u0);
RWByteAddressBuffer in1 : register(u1);
RWByteAddressBuffer in2 : register(u2);
RWByteAddressBuffer in3 : register(u3);

uint Byte1(uint o) { return (in1.Load(o & ~3u) >> ((o & 3u) * 8u)) & 0xFFu; }
uint Byte2(uint o) { return (in2.Load(o & ~3u) >> ((o & 3u) * 8u)) & 0xFFu; }
uint Byte3(uint o) { return (in3.Load(o & ~3u) >> ((o & 3u) * 8u)) & 0xFFu; }

// Writes the bytes [lo, hi) of the 4-byte word at `word` (out0) from v, leaving the word's other bytes alone.
void StoreBytes(uint word, uint lo, uint hi, uint v) {
  if (lo == word && hi == word + 4u) { out0.Store(word, v); return; }
  uint mask = 0u;
  for (uint b = lo; b < hi; ++b) mask |= 0xFFu << ((b - word) * 8u);
  out0.InterlockedAnd(word, ~mask);
  out0.InterlockedOr(word, v & mask);
}

#if defined(KERNEL_YUV420) || defined(KERNEL_I422) || defined(KERNEL_PACKED422)
cbuffer Params : register(b0) {
  uint yOff, uOff, vOff, outOff;      // byte offsets: Y (or packed) plane in in1, U in in2, V in in3, output in out0
  uint yPitch, uPitch, vPitch, outPitch;
  uint w, h, cw, ch;                  // output size; 4:2:0 chroma plane size
  uint step, yO, uO, vO;              // 4:2:0: chroma sample step (NV12 2, I420 1); packed: byte offsets in a macropixel
  float yScale, yBias, cScale, rv;
  float gu, gv, bu, pad0;
};

uint YuvToRgba(float y, float u, float v) {
  float Y = (y - yBias) * yScale;
  float U = (u - 128.0) * cScale;
  float V = (v - 128.0) * cScale;
  uint r = uint(clamp(Y + rv * V, 0.0, 255.0) + 0.5);
  uint g = uint(clamp(Y + gu * U + gv * V, 0.0, 255.0) + 0.5);
  uint b = uint(clamp(Y + bu * U, 0.0, 255.0) + 0.5);
  return r | (g << 8) | (b << 16) | 0xFF000000u;
}

void Put(uint row, uint x, float y, float u, float v) {
  out0.Store(outOff + row * outPitch + x * 4u, YuvToRgba(y, u, v));
}
#endif

#if defined(KERNEL_YUV420)
float2 C420(int x, int y) {
  x = clamp(x, 0, int(cw) - 1);
  y = clamp(y, 0, int(ch) - 1);
  return float2(Byte2(uOff + uint(y) * uPitch + uint(x) * step), Byte3(vOff + uint(y) * vPitch + uint(x) * step));
}

// One thread per chroma sample (2x2 pixels), chroma interpolated at the MPEG-2 sample positions (as kernels.cu).
[numthreads(16, 16, 1)]
void yuv420(uint3 id : SV_DispatchThreadID) {
  int cx = int(id.x), cy = int(id.y);
  uint x = id.x * 2u, yy = id.y * 2u;
  if (x >= w || yy >= h) return;
  float2 up = C420(cx, cy - 1), upR = C420(cx + 1, cy - 1);
  float2 mid = C420(cx, cy), midR = C420(cx + 1, cy);
  float2 dn = C420(cx, cy + 1), dnR = C420(cx + 1, cy + 1);
  // Row 2cy sits 1/4 of the way from chroma row cy toward cy-1; row 2cy+1 1/4 toward cy+1.
  float2 rowL[2] = {lerp(mid, up, 0.25), lerp(mid, dn, 0.25)};
  float2 rowR[2] = {lerp(midR, upR, 0.25), lerp(midR, dnR, 0.25)};
  [unroll] for (uint dy = 0u; dy < 2u; ++dy) {
    uint row = yy + dy;
    if (row >= h) break;
    float2 even = rowL[dy], odd = lerp(rowL[dy], rowR[dy], 0.5);
    Put(row, x, Byte1(yOff + row * yPitch + x), even.x, even.y);
    if (x + 1u < w) Put(row, x + 1u, Byte1(yOff + row * yPitch + x + 1u), odd.x, odd.y);
  }
}
#endif

#if defined(KERNEL_I422)
[numthreads(16, 16, 1)]
void i422(uint3 id : SV_DispatchThreadID) {
  uint cx = id.x, row = id.y, x = cx * 2u;
  if (x >= w || row >= h) return;
  uint nx = min(cx + 1u, (w + 1u) / 2u - 1u);
  float u = Byte2(uOff + row * uPitch + cx), v = Byte3(vOff + row * vPitch + cx);
  float u1 = 0.5 * (u + Byte2(uOff + row * uPitch + nx)), v1 = 0.5 * (v + Byte3(vOff + row * vPitch + nx));
  Put(row, x, Byte1(yOff + row * yPitch + x), u, v);
  if (x + 1u < w) Put(row, x + 1u, Byte1(yOff + row * yPitch + x + 1u), u1, v1);
}
#endif

#if defined(KERNEL_PACKED422)
// One thread per 4-byte macropixel (two pixels). YUY2: Y0 U Y1 V    UYVY: U Y0 V Y1
[numthreads(16, 16, 1)]
void packed422(uint3 id : SV_DispatchThreadID) {
  uint cx = id.x, row = id.y, x = cx * 2u;
  if (x >= w || row >= h) return;
  uint m = yOff + row * yPitch + cx * 4u;
  uint n = (cx + 1u) * 2u < w ? m + 4u : m;  // next macropixel (clamped at the right edge)
  float u = Byte1(m + uO), v = Byte1(m + vO);
  float u1 = 0.5 * (u + Byte1(n + uO)), v1 = 0.5 * (v + Byte1(n + vO));
  Put(row, x, Byte1(m + yO), u, v);
  if (x + 1u < w) Put(row, x + 1u, Byte1(m + yO + 2u), u1, v1);
}
#endif

#if defined(KERNEL_BGRA)
cbuffer Params : register(b0) {
  uint srcOff, outOff, pitch, outPitch;
  uint w, h, bottomUp, pad0;
};

[numthreads(16, 16, 1)]
void bgra(uint3 id : SV_DispatchThreadID) {
  if (id.x >= w || id.y >= h) return;
  uint srow = bottomUp != 0u ? h - 1u - id.y : id.y;
  uint s = srcOff + srow * pitch + id.x * 4u;
  uint p = (s & 3u) == 0u ? in1.Load(s) : Byte1(s) | (Byte1(s + 1u) << 8) | (Byte1(s + 2u) << 16);
  out0.Store(outOff + id.y * outPitch + id.x * 4u, ((p >> 16) & 0xFFu) | (p & 0xFF00u) | ((p & 0xFFu) << 16) | 0xFF000000u);
}
#endif

#if defined(KERNEL_DIFF)
cbuffer Params : register(b0) {
  uint aOff, bOff, aPitch, bPitch;
  uint sw, sh, step, resOff;          // sample grid; result: two little-endian uint64 at resOff in out0 (zeroed)
};

groupshared uint gSum[256];
groupshared uint gCount[256];

int Luma(uint p) { return int(((p & 0xFFu) * 77u + ((p >> 8) & 0xFFu) * 150u + ((p >> 16) & 0xFFu) * 29u) >> 8); }

// Sum of |luma difference| and count of differences > 12 on a sparse grid. The 32-bit sums can't overflow (at most
// 255 per sample) and go into the low halves of the two 64-bit results.
[numthreads(16, 16, 1)]
void diff(uint3 id : SV_DispatchThreadID, uint gi : SV_GroupIndex) {
  uint d = 0u, big = 0u;
  if (id.x < sw && id.y < sh) {
    uint x = id.x * step, y = id.y * step;
    d = uint(abs(Luma(in1.Load(aOff + y * aPitch + x * 4u)) - Luma(in2.Load(bOff + y * bPitch + x * 4u))));
    big = d > 12u ? 1u : 0u;
  }
  gSum[gi] = d;
  gCount[gi] = big;
  GroupMemoryBarrierWithGroupSync();
  [unroll] for (uint s = 128u; s > 0u; s >>= 1) {
    if (gi < s) {
      gSum[gi] += gSum[gi + s];
      gCount[gi] += gCount[gi + s];
    }
    GroupMemoryBarrierWithGroupSync();
  }
  if (gi == 0u) {
    out0.InterlockedAdd(resOff, gSum[0]);
    out0.InterlockedAdd(resOff + 8u, gCount[0]);
  }
}
#endif

#if defined(KERNEL_FILL)
cbuffer Params : register(b0) {
  uint dstOff, pitch, rowBytes, rows;
  uint value, pad0, pad1, pad2;       // the byte repeated 4 times
};

// One thread per 4-byte word of a row (from the word holding the row's first byte).
[numthreads(64, 1, 1)]
void fill(uint3 id : SV_DispatchThreadID) {
  if (id.y >= rows) return;
  uint start = dstOff + id.y * pitch, end = start + rowBytes;
  uint word = (start & ~3u) + id.x * 4u;
  if (word >= end) return;
  StoreBytes(word, max(word, start), min(word + 4u, end), value);
}
#endif

#if defined(KERNEL_COPY)
cbuffer Params : register(b0) {
  uint dstOff, dstPitch, srcOff, srcPitch;
  uint rowBytes, rows, pad0, pad1;
};

// Copies rows from in1 to out0 (they may be the same buffer if the ranges don't overlap), one thread per destination
// word.
[numthreads(64, 1, 1)]
void copy(uint3 id : SV_DispatchThreadID) {
  if (id.y >= rows) return;
  uint start = dstOff + id.y * dstPitch, end = start + rowBytes;
  uint word = (start & ~3u) + id.x * 4u;
  if (word >= end) return;
  uint lo = max(word, start), hi = min(word + 4u, end);
  uint src = srcOff + id.y * srcPitch + (lo - start);  // the source of byte lo
  uint v = 0u;
  if (lo == word && hi == word + 4u && (src & 3u) == 0u) {
    v = in1.Load(src);
  } else {
    for (uint b = lo; b < hi; ++b) v |= Byte1(src + (b - lo)) << ((b - word) * 8u);
  }
  StoreBytes(word, lo, hi, v);
}
#endif
)HLSL";
// shader-check: comp yuv420:KERNEL_YUV420 comp i422:KERNEL_I422 comp packed422:KERNEL_PACKED422 comp bgra:KERNEL_BGRA comp diff:KERNEL_DIFF comp fill:KERNEL_FILL comp copy:KERNEL_COPY

enum Kernel { kYuv420, kI422, kPacked422, kBgra, kDiff, kFill, kCopy, kKernelCount };
const char* const kKernelNames[kKernelCount] = {"yuv420", "i422", "packed422", "bgra", "diff", "fill", "copy"};
const char* const kKernelMacros[kKernelCount] = {"KERNEL_YUV420", "KERNEL_I422", "KERNEL_PACKED422", "KERNEL_BGRA",
                                                 "KERNEL_DIFF",   "KERNEL_FILL", "KERNEL_COPY"};
constexpr UINT kMaxConstants = 24;  // 32-bit root constants (the largest Params block)
constexpr UINT kBuffers = 4;        // root UAVs u0..u3

// The 4:2:0, 4:2:2 and packed kernels' root constants (keep in sync with their Params block).
struct ColorConstants {
  uint32_t yOff, uOff, vOff, outOff;
  uint32_t yPitch, uPitch, vPitch, outPitch;
  uint32_t w, h, cw, ch;
  uint32_t step, yO, uO, vO;
  float yScale, yBias, cScale, rv;
  float gu, gv, bu, pad0;
};
static_assert(sizeof(ColorConstants) == kMaxConstants * 4, "ColorConstants must match the HLSL Params block");

// Same coefficients as MakeCoeffs in kernels.cu.
void SetColor(ColorConstants& c, ColorParams cp) {
  if (cp.fullRange) { c.yScale = 1.0f; c.yBias = 0.0f; c.cScale = 1.0f; }
  else { c.yScale = 255.0f / 219.0f; c.yBias = 16.0f; c.cScale = 255.0f / 224.0f; }
  if (cp.bt709) { c.rv = 1.5748f; c.gu = -0.1873f; c.gv = -0.4681f; c.bu = 1.8556f; }
  else { c.rv = 1.402f; c.gu = -0.344136f; c.gv = -0.714136f; c.bu = 1.772f; }
}

constexpr int kDiffStep = 4;  // sample every 4th pixel in x and y (as kernels.cu)

// ------------------------------------------------------------------ device, allocations, streams

struct Allocation {
  ID3D12Resource* res = nullptr;
  UINT64 size = 0;
};

// An upload or readback buffer of a stream, mapped for its lifetime.
struct Staging {
  ID3D12Resource* res = nullptr;
  uint8_t* cpu = nullptr;
  UINT64 size = 0, used = 0;
  UINT64 busyUntil = 0;  // the stream's fence value after which nothing on the GPU uses it
};

// A device to host copy finished by Sync: rows of `rowBytes` from staging to the caller's memory.
struct PendingRead {
  uint8_t* dst;
  size_t dstPitch;
  const uint8_t* src;
  size_t rowBytes, rows;
  UINT64 value;  // done when the stream's fence reaches this
};

struct Stream {
  std::mutex mu;
  ID3D12CommandQueue* queue = nullptr;
  ID3D12Fence* fence = nullptr;
  HANDLE event = nullptr;
  UINT64 submitted = 0;  // the last fence value signalled
  std::vector<std::pair<ID3D12CommandAllocator*, UINT64>> idle;  // allocators, free once the fence reaches the value
  ID3D12CommandAllocator* alloc = nullptr;                       // the open list's
  ID3D12GraphicsCommandList* list = nullptr;
  bool open = false;
  std::vector<std::pair<ID3D12Resource*, D3D12_RESOURCE_STATES>> states;  // buffers used by the open list
  bool uavWritten = false;  // a kernel has written since the last UAV barrier
  std::vector<Staging> upload, readback;
  std::vector<PendingRead> reads;
};

struct Kernels {
  ID3D12RootSignature* root = nullptr;
  ID3D12PipelineState* pso[kKernelCount] = {};
};

std::mutex g_mu;  // everything below
ID3D12Device* g_device = nullptr;
std::map<UINT64, Allocation> g_allocs;  // by GPU virtual address
std::vector<Stream*> g_streams;
Kernels g_kernels;

Stream* AsStream(GpuStream s) { return reinterpret_cast<Stream*>(s); }

// The allocation a device pointer points into, and the offset in it.
bool Resolve(const void* p, ID3D12Resource** res, UINT64* offset) {
  UINT64 a = reinterpret_cast<UINT64>(p);
  std::lock_guard<std::mutex> l(g_mu);
  auto it = g_allocs.upper_bound(a);
  if (it == g_allocs.begin()) return false;
  --it;
  if (a >= it->first + it->second.size) return false;
  *res = it->second.res;
  *offset = a - it->first;
  return true;
}

bool ResolveLogged(const void* p, ID3D12Resource** res, UINT64* offset) {
  if (Resolve(p, res, offset)) return true;
  static bool warned = false;
  if (!warned) { warned = true; LogF("d3d12: a device pointer is not GPU memory"); }
  return false;
}

void Transition(ID3D12GraphicsCommandList* list, ID3D12Resource* r, UINT sub, D3D12_RESOURCE_STATES from,
                D3D12_RESOURCE_STATES to) {
  D3D12_RESOURCE_BARRIER b = {};
  b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
  b.Transition.pResource = r;
  b.Transition.Subresource = sub;
  b.Transition.StateBefore = from;
  b.Transition.StateAfter = to;
  list->ResourceBarrier(1, &b);
}

// Starts the stream's command list if it isn't recording. Caller holds s.mu.
bool Open(Stream& s) {
  if (s.open) return true;
  UINT64 done = s.fence->GetCompletedValue();
  ID3D12CommandAllocator* a = nullptr;
  for (auto it = s.idle.begin(); it != s.idle.end(); ++it) {
    if (it->second <= done) {
      a = it->first;
      s.idle.erase(it);
      break;
    }
  }
  if (!a && FAILED(g_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COMPUTE, IID_PPV_ARGS(&a)))) {
    LogF("d3d12: CreateCommandAllocator failed");
    return false;
  }
  HRESULT hr = a->Reset();
  if (SUCCEEDED(hr)) {
    hr = s.list ? s.list->Reset(a, nullptr)
                : g_device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_COMPUTE, a, nullptr, IID_PPV_ARGS(&s.list));
  }
  if (FAILED(hr)) {
    LogF("d3d12: could not start a command list (0x%08lx)", static_cast<unsigned long>(hr));
    s.idle.push_back({a, 0});
    return false;
  }
  s.alloc = a;
  s.open = true;
  s.states.clear();
  s.uavWritten = false;
  return true;
}

// Submits the open command list, if any. Caller holds s.mu.
bool Submit(Stream& s) {
  if (!s.open) return true;
  s.open = false;
  HRESULT hr = s.list->Close();
  if (SUCCEEDED(hr)) {
    ID3D12CommandList* lists[] = {s.list};
    s.queue->ExecuteCommandLists(1, lists);
  } else {
    LogF("d3d12: closing a command list failed (0x%08lx)", static_cast<unsigned long>(hr));
  }
  s.queue->Signal(s.fence, ++s.submitted);
  s.idle.push_back({s.alloc, s.submitted});
  s.alloc = nullptr;
  s.states.clear();
  return SUCCEEDED(hr);
}

// Finishes the device to host copies the GPU has completed and frees the staging space it no longer uses (in that
// order: a read's staging must not be reused before its data is copied out). Caller holds s.mu.
void Retire(Stream& s) {
  UINT64 done = s.fence->GetCompletedValue();
  for (auto it = s.reads.begin(); it != s.reads.end();) {
    if (it->value > done) { ++it; continue; }
    if (it->dstPitch == it->rowBytes) {
      memcpy(it->dst, it->src, it->rowBytes * it->rows);
    } else {
      for (size_t r = 0; r < it->rows; ++r) memcpy(it->dst + r * it->dstPitch, it->src + r * it->rowBytes, it->rowBytes);
    }
    it = s.reads.erase(it);
  }
  for (auto* pool : {&s.upload, &s.readback})
    for (Staging& b : *pool)
      if (b.busyUntil <= done) b.used = 0;
}

// Submits, waits for the GPU, then retires. Caller holds s.mu.
bool Finish(Stream& s) {
  bool ok = Submit(s);
  if (s.fence->GetCompletedValue() < s.submitted) {
    s.fence->SetEventOnCompletion(s.submitted, s.event);
    if (WaitForSingleObject(s.event, 10000) != WAIT_OBJECT_0) {
      LogF("d3d12: the GPU did not finish a stream's work in 10 s (device removed: 0x%08lx)",
           static_cast<unsigned long>(g_device->GetDeviceRemovedReason()));
      return false;
    }
  }
  Retire(s);
  return ok;
}

// `bytes` of upload or readback memory for the open list. Caller holds s.mu.
bool Stage(Stream& s, bool upload, UINT64 bytes, ID3D12Resource** res, UINT64* offset, uint8_t** cpu) {
  Retire(s);
  std::vector<Staging>& pool = upload ? s.upload : s.readback;
  UINT64 next = s.submitted + 1;  // the value the open list will signal
  for (Staging& b : pool) {
    UINT64 o = AlignUp(b.used, 512);  // texture copies need 512-byte aligned footprints
    if (o + bytes <= b.size) {
      b.used = o + bytes;
      b.busyUntil = next;
      *res = b.res;
      *offset = o;
      *cpu = b.cpu + o;
      return true;
    }
  }
  Staging b;
  b.size = AlignUp(std::max<UINT64>(bytes, 8u << 20), 64u << 10);
  D3D12_HEAP_PROPERTIES hp = {};
  hp.Type = upload ? D3D12_HEAP_TYPE_UPLOAD : D3D12_HEAP_TYPE_READBACK;
  D3D12_RESOURCE_DESC d = {};
  d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  d.Width = b.size;
  d.Height = 1;
  d.DepthOrArraySize = 1;
  d.MipLevels = 1;
  d.SampleDesc.Count = 1;
  d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  D3D12_RESOURCE_STATES state = upload ? D3D12_RESOURCE_STATE_GENERIC_READ : D3D12_RESOURCE_STATE_COPY_DEST;
  if (FAILED(g_device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, state, nullptr, IID_PPV_ARGS(&b.res)))) {
    LogF("d3d12: could not create a %llu MB %s buffer", static_cast<unsigned long long>(b.size >> 20),
         upload ? "upload" : "readback");
    return false;
  }
  D3D12_RANGE none = {0, 0};
  void* p = nullptr;
  if (FAILED(b.res->Map(0, upload ? &none : nullptr, &p))) {
    SafeRelease(b.res);
    return false;
  }
  b.cpu = static_cast<uint8_t*>(p);
  b.used = bytes;
  b.busyUntil = next;
  *res = b.res;
  *offset = 0;
  *cpu = b.cpu;
  pool.push_back(b);
  return true;
}

// Puts a buffer in `state` for the open list (each list starts with every buffer in COMMON). Caller holds s.mu.
void Use(Stream& s, ID3D12Resource* r, D3D12_RESOURCE_STATES state) {
  for (auto& e : s.states) {
    if (e.first != r) continue;
    if (e.second != state) {
      Transition(s.list, r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, e.second, state);
      e.second = state;
    }
    return;
  }
  Transition(s.list, r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COMMON, state);
  s.states.push_back({r, state});
}

// A kernel's buffer argument.
struct Arg {
  ID3D12Resource* res = nullptr;
  UINT64 off = 0;
};

bool Args(std::initializer_list<const void*> ptrs, Arg* out) {
  for (const void* p : ptrs) {
    if (!ResolveLogged(p, &out->res, &out->off) || out->off > UINT32_MAX) return false;
    ++out;
  }
  return true;
}

// Records one kernel on the stream: `bufs` in u0, u1, ... (unused slots repeat u0).
void Dispatch(GpuStream gs, Kernel k, const void* constants, size_t constantBytes, const Arg* bufs, int nbufs, UINT gx,
              UINT gy) {
  Stream* sp = AsStream(gs);
  if (!sp || gx == 0 || gy == 0 || !g_kernels.pso[k]) return;
  Stream& s = *sp;
  std::lock_guard<std::mutex> l(s.mu);
  if (!Open(s)) return;
  for (int i = 0; i < nbufs; ++i) Use(s, bufs[i].res, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
  if (s.uavWritten) {
    D3D12_RESOURCE_BARRIER b = {};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;  // all UAVs: the previous kernel's writes land first
    s.list->ResourceBarrier(1, &b);
  }
  s.list->SetComputeRootSignature(g_kernels.root);
  s.list->SetPipelineState(g_kernels.pso[k]);
  s.list->SetComputeRoot32BitConstants(0, UINT(constantBytes / 4), constants, 0);
  for (UINT i = 0; i < kBuffers; ++i) {
    const Arg& a = bufs[int(i) < nbufs ? i : 0];
    s.list->SetComputeRootUnorderedAccessView(1 + i, a.res->GetGPUVirtualAddress());
  }
  s.list->Dispatch(gx, gy, 1);
  s.uavWritten = true;
}

UINT Groups(UINT64 n, UINT size) { return UINT((n + size - 1) / size); }

// Thread groups (64 threads, one per 4-byte word) for rows of rowBytes: a row may start up to 3 bytes into a word.
UINT RowGroups(UINT64 rowBytes) { return Groups((rowBytes + 3 + 3) / 4, 64); }

// Fills rows with a byte value (fill kernel). Rows must fit one dispatch (<= 65535 rows of <= 8 MB).
void Fill(GpuStream s, const Arg& dst, UINT64 pitch, int value, UINT64 rowBytes, UINT64 rows) {
  uint32_t c[8] = {uint32_t(dst.off), uint32_t(pitch), uint32_t(rowBytes), uint32_t(rows),
                   uint32_t(value & 0xFF) * 0x01010101u, 0, 0, 0};
  Dispatch(s, kFill, c, sizeof(c), &dst, 1, RowGroups(rowBytes), UINT(rows));
}

// Copies rows between device buffers with the copy kernel.
void CopyRows(GpuStream s, const Arg& dst, UINT64 dstPitch, const Arg& src, UINT64 srcPitch, UINT64 rowBytes,
              UINT64 rows) {
  uint32_t c[8] = {uint32_t(dst.off), uint32_t(dstPitch), uint32_t(src.off), uint32_t(srcPitch),
                   uint32_t(rowBytes), uint32_t(rows), 0, 0};
  Arg bufs[2] = {dst, src};
  Dispatch(s, kCopy, c, sizeof(c), bufs, 2, RowGroups(rowBytes), UINT(rows));
}

bool CompileKernels(ID3D12Device* dev) {
  D3D12_ROOT_PARAMETER params[1 + kBuffers] = {};
  params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
  params[0].Constants.Num32BitValues = kMaxConstants;
  params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
  for (UINT i = 0; i < kBuffers; ++i) {
    params[1 + i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    params[1 + i].Descriptor.ShaderRegister = i;
    params[1 + i].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
  }
  D3D12_ROOT_SIGNATURE_DESC rd = {};
  rd.NumParameters = 1 + kBuffers;
  rd.pParameters = params;
  ID3DBlob *sig = nullptr, *errb = nullptr;
  if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &errb))) {
    LogF("d3d12: root signature: %s", errb ? static_cast<const char*>(errb->GetBufferPointer()) : "?");
    SafeRelease(errb);
    return false;
  }
  HRESULT hr = dev->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(),
                                        IID_PPV_ARGS(&g_kernels.root));
  SafeRelease(sig);
  if (FAILED(hr)) { LogF("d3d12: CreateRootSignature failed"); return false; }

  for (int k = 0; k < kKernelCount; ++k) {
    D3D_SHADER_MACRO defines[] = {{kKernelMacros[k], "1"}, {nullptr, nullptr}};
    ID3DBlob* code = nullptr;
    hr = D3DCompile(kKernelsHlsl, sizeof(kKernelsHlsl) - 1, "gpu_d3d12", defines, nullptr, kKernelNames[k], "cs_5_0",
                    D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errb);
    if (FAILED(hr)) {
      LogF("d3d12: kernel %s failed to compile: %s", kKernelNames[k],
           errb ? static_cast<const char*>(errb->GetBufferPointer()) : "?");
      SafeRelease(errb);
      return false;
    }
    SafeRelease(errb);
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd = {};
    pd.pRootSignature = g_kernels.root;
    pd.CS = {code->GetBufferPointer(), code->GetBufferSize()};
    hr = dev->CreateComputePipelineState(&pd, IID_PPV_ARGS(&g_kernels.pso[k]));
    code->Release();
    if (FAILED(hr)) { LogF("d3d12: CreateComputePipelineState %s failed", kKernelNames[k]); return false; }
  }
  return true;
}

void ReleaseKernels() {
  for (auto& p : g_kernels.pso) SafeRelease(p);
  SafeRelease(g_kernels.root);
}

void DestroyStreamObject(Stream* s) {
  for (auto& a : s->idle) SafeRelease(a.first);
  SafeRelease(s->alloc);
  SafeRelease(s->list);
  for (auto* pool : {&s->upload, &s->readback})
    for (Staging& b : *pool) SafeRelease(b.res);
  SafeRelease(s->fence);
  SafeRelease(s->queue);
  if (s->event) CloseHandle(s->event);
  delete s;
}

}  // namespace

// ------------------------------------------------------------------ gpu_d3d12.h

namespace gpu_d3d12 {

ID3D12Device* Device() {
  std::lock_guard<std::mutex> l(g_mu);
  return g_device;
}

bool Activate(ID3D12Device* device) {
  std::lock_guard<std::mutex> l(g_mu);
  if (device == g_device) return true;
  if (g_device) {
    if (!g_streams.empty()) LogF("d3d12: %d stream(s) still open at shutdown", int(g_streams.size()));
    if (!g_allocs.empty()) LogF("d3d12: %d allocation(s) still live at shutdown", int(g_allocs.size()));
    for (Stream* s : g_streams) {
      std::lock_guard<std::mutex> sl(s->mu);
      Finish(*s);
    }
    for (Stream* s : g_streams) DestroyStreamObject(s);
    g_streams.clear();
    for (auto& a : g_allocs) SafeRelease(a.second.res);
    g_allocs.clear();
    ReleaseKernels();
    SafeRelease(g_device);
  }
  if (!device) return true;
  double t0 = NowSec();
  if (!CompileKernels(device)) {
    ReleaseKernels();
    return false;
  }
  g_device = device;
  g_device->AddRef();
  LogF("d3d12: compute kernels ready in %.0f ms", (NowSec() - t0) * 1000);
  return true;
}

bool CopyImageToTexture(const GpuImage& img, ID3D12Resource* tex, GpuStream gs) {
  Stream* sp = AsStream(gs);
  ID3D12Resource* buf = nullptr;
  UINT64 off = 0;
  if (!sp || !tex || !img.Valid() || !ResolveLogged(img.ptr, &buf, &off)) return false;
  D3D12_RESOURCE_DESC td = tex->GetDesc();
  if (off % D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT || img.pitch % D3D12_TEXTURE_DATA_PITCH_ALIGNMENT ||
      td.Width != UINT64(img.width) || td.Height != UINT(img.height)) {
    LogF("d3d12: image and texture don't match for a copy");
    return false;
  }
  bool simultaneous = (td.Flags & D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS) != 0;
  Stream& s = *sp;
  std::lock_guard<std::mutex> l(s.mu);
  if (!Open(s)) return false;
  Use(s, buf, D3D12_RESOURCE_STATE_COPY_SOURCE);
  if (!simultaneous) Transition(s.list, tex, 0, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
  D3D12_TEXTURE_COPY_LOCATION dst = {};
  dst.pResource = tex;
  dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
  D3D12_TEXTURE_COPY_LOCATION src = {};
  src.pResource = buf;
  src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
  src.PlacedFootprint.Offset = off;
  src.PlacedFootprint.Footprint = {td.Format, UINT(img.width), UINT(img.height), 1, UINT(img.pitch)};
  s.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
  if (!simultaneous) Transition(s.list, tex, 0, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
  return true;
}

bool CopyTextureToImage(ID3D12Resource* tex, GpuImage& img, GpuStream gs) {
  Stream* sp = AsStream(gs);
  ID3D12Resource* buf = nullptr;
  UINT64 off = 0;
  if (!sp || !tex || !img.Valid() || !ResolveLogged(img.ptr, &buf, &off)) return false;
  D3D12_RESOURCE_DESC td = tex->GetDesc();
  if (off % D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT || img.pitch % D3D12_TEXTURE_DATA_PITCH_ALIGNMENT ||
      td.Width != UINT64(img.width) || td.Height != UINT(img.height)) {
    LogF("d3d12: texture and image don't match for a copy");
    return false;
  }
  bool simultaneous = (td.Flags & D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS) != 0;
  Stream& s = *sp;
  std::lock_guard<std::mutex> l(s.mu);
  if (!Open(s)) return false;
  Use(s, buf, D3D12_RESOURCE_STATE_COPY_DEST);
  if (!simultaneous) Transition(s.list, tex, 0, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
  D3D12_TEXTURE_COPY_LOCATION dst = {};
  dst.pResource = buf;
  dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
  dst.PlacedFootprint.Offset = off;
  dst.PlacedFootprint.Footprint = {td.Format, UINT(img.width), UINT(img.height), 1, UINT(img.pitch)};
  D3D12_TEXTURE_COPY_LOCATION src = {};
  src.pResource = tex;
  src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
  s.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
  if (!simultaneous) Transition(s.list, tex, 0, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
  return true;
}

namespace {
// The two planes of array slice `slice` of an NV12 texture: subresources, footprints at offsets 0 and uvOffset.
struct Nv12Planes {
  UINT sub[2] = {};
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp[2] = {};
  Nv12Layout layout;
};

bool Nv12PlanesOf(ID3D12Resource* tex, unsigned slice, Nv12Planes* p) {
  D3D12_RESOURCE_DESC td = tex->GetDesc();
  if (td.Format != DXGI_FORMAT_NV12 || slice >= td.DepthOrArraySize) return false;
  ID3D12Device* dev = Device();
  if (!dev) return false;
  UINT rows[2] = {};
  UINT64 rowBytes[2] = {}, total[2] = {};
  for (UINT plane = 0; plane < 2; ++plane) {
    // D3D12CalcSubresource: mip + array slice * mips + plane * mips * array size.
    p->sub[plane] = slice * td.MipLevels + plane * td.MipLevels * td.DepthOrArraySize;
    dev->GetCopyableFootprints(&td, p->sub[plane], 1, 0, &p->fp[plane], &rows[plane], &rowBytes[plane], &total[plane]);
  }
  p->layout.yPitch = p->fp[0].Footprint.RowPitch;
  p->layout.uvPitch = p->fp[1].Footprint.RowPitch;
  p->layout.uvOffset = AlignUp(UINT64(rows[0]) * p->fp[0].Footprint.RowPitch, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);
  p->layout.bytes = p->layout.uvOffset + UINT64(rows[1]) * p->fp[1].Footprint.RowPitch;
  p->fp[0].Offset = 0;
  p->fp[1].Offset = p->layout.uvOffset;
  return true;
}
}  // namespace

Nv12Layout Nv12LayoutOf(ID3D12Resource* tex) {
  Nv12Planes p;
  if (!tex || !Nv12PlanesOf(tex, 0, &p)) return {};
  return p.layout;
}

bool CopyNv12ToBuffer(ID3D12Resource* tex, unsigned slice, void* dstPtr, GpuStream gs) {
  Stream* sp = AsStream(gs);
  Nv12Planes p;
  ID3D12Resource* buf = nullptr;
  UINT64 off = 0;
  if (!sp || !tex || !Nv12PlanesOf(tex, slice, &p) || !ResolveLogged(dstPtr, &buf, &off)) return false;
  if (off % D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT || buf->GetDesc().Width < off + p.layout.bytes) {
    LogF("d3d12: NV12 copy destination is misaligned or too small");
    return false;
  }
  Stream& s = *sp;
  std::lock_guard<std::mutex> l(s.mu);
  if (!Open(s)) return false;
  Use(s, buf, D3D12_RESOURCE_STATE_COPY_DEST);
  // Only this slice's planes: the decoder may be writing other slices of a texture array meanwhile.
  for (UINT sub : p.sub) Transition(s.list, tex, sub, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
  for (int plane = 0; plane < 2; ++plane) {
    D3D12_TEXTURE_COPY_LOCATION dst = {};
    dst.pResource = buf;
    dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint = p.fp[plane];
    dst.PlacedFootprint.Offset += off;
    D3D12_TEXTURE_COPY_LOCATION src = {};
    src.pResource = tex;
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    src.SubresourceIndex = p.sub[plane];
    s.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
  }
  for (UINT sub : p.sub) Transition(s.list, tex, sub, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
  return true;
}

bool Wait(GpuStream gs, ID3D12Fence* fence, UINT64 value) {
  Stream* sp = AsStream(gs);
  if (!sp || !fence) return false;
  std::lock_guard<std::mutex> l(sp->mu);
  bool ok = Submit(*sp);
  return SUCCEEDED(sp->queue->Wait(fence, value)) && ok;
}

bool Signal(GpuStream gs, ID3D12Fence* fence, UINT64 value) {
  Stream* sp = AsStream(gs);
  if (!sp || !fence) return false;
  std::lock_guard<std::mutex> l(sp->mu);
  bool ok = Submit(*sp);
  return SUCCEEDED(sp->queue->Signal(fence, value)) && ok;
}

// ------------------------------------------------------------------ gpu.h (forwarded by gpu_select.cpp)

const char* BackendName() { return "d3d12"; }

bool SetDevice(int) { return Device() != nullptr; }

GpuStream CreateStream() {
  ID3D12Device* dev = Device();
  if (!dev) return nullptr;
  auto* s = new Stream();
  D3D12_COMMAND_QUEUE_DESC qd = {};
  qd.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
  if (FAILED(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&s->queue))) ||
      FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&s->fence))) ||
      !(s->event = CreateEventW(nullptr, FALSE, FALSE, nullptr))) {
    LogF("d3d12: could not create a stream");
    DestroyStreamObject(s);
    return nullptr;
  }
  std::lock_guard<std::mutex> l(g_mu);
  g_streams.push_back(s);
  return reinterpret_cast<GpuStream>(s);
}

void DestroyStream(GpuStream gs) {
  Stream* s = AsStream(gs);
  if (!s) return;
  {
    std::lock_guard<std::mutex> l(s->mu);
    Finish(*s);
  }
  {
    std::lock_guard<std::mutex> l(g_mu);
    g_streams.erase(std::remove(g_streams.begin(), g_streams.end(), s), g_streams.end());
  }
  DestroyStreamObject(s);
}

bool Sync(GpuStream gs) {
  Stream* s = AsStream(gs);
  if (!s) return true;
  std::lock_guard<std::mutex> l(s->mu);
  return Finish(*s);
}

void* Alloc(size_t bytes) {
  ID3D12Device* dev = Device();
  if (!dev) return nullptr;
  D3D12_HEAP_PROPERTIES hp = {};
  hp.Type = D3D12_HEAP_TYPE_DEFAULT;
  D3D12_RESOURCE_DESC d = {};
  d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  d.Width = AlignUp(std::max<UINT64>(bytes, 16), 256);
  d.Height = 1;
  d.DepthOrArraySize = 1;
  d.MipLevels = 1;
  d.SampleDesc.Count = 1;
  d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
  Allocation a;
  if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                          IID_PPV_ARGS(&a.res)))) {
    LogF("d3d12: out of GPU memory (%llu bytes)", static_cast<unsigned long long>(bytes));
    return nullptr;
  }
  a.size = d.Width;
  UINT64 va = a.res->GetGPUVirtualAddress();
  std::lock_guard<std::mutex> l(g_mu);
  g_allocs[va] = a;
  return reinterpret_cast<void*>(va);
}

bool AllocPitch(void** ptr, size_t* pitch, size_t rowBytes, size_t rows) {
  size_t p = AlignUp(rowBytes, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT);  // so images can be copied to textures
  void* mem = Alloc(p * rows);
  if (!mem) { *ptr = nullptr; return false; }
  *ptr = mem;
  *pitch = p;
  return true;
}

// Like cudaFree, waits for the GPU: whatever is still queued may use the memory.
void Free(void* ptr) {
  if (!ptr) return;
  std::vector<Stream*> streams;
  {
    std::lock_guard<std::mutex> l(g_mu);
    streams = g_streams;
  }
  for (Stream* s : streams) {
    std::lock_guard<std::mutex> l(s->mu);
    Finish(*s);
  }
  std::lock_guard<std::mutex> l(g_mu);
  auto it = g_allocs.find(reinterpret_cast<UINT64>(ptr));
  if (it == g_allocs.end()) { LogF("d3d12: Free of an unknown pointer"); return; }
  SafeRelease(it->second.res);
  g_allocs.erase(it);
}

void* AllocHost(size_t bytes) { return malloc(bytes); }
void FreeHost(void* ptr) { free(ptr); }

bool Copy2D(void* dst, size_t dstPitch, const void* src, size_t srcPitch, size_t rowBytes, size_t rows,
            gpu::Copy kind, GpuStream gs) {
  Stream* sp = AsStream(gs);
  if (!sp) return false;
  if (rowBytes == 0 || rows == 0) return true;
  bool tightDst = rows == 1 || dstPitch == rowBytes, tightSrc = rows == 1 || srcPitch == rowBytes;
  Stream& s = *sp;

  if (kind == gpu::Copy::HostToDevice) {
    Arg d;
    if (!ResolveLogged(dst, &d.res, &d.off)) return false;
    std::lock_guard<std::mutex> l(s.mu);
    ID3D12Resource* st = nullptr;
    UINT64 so = 0;
    uint8_t* cpu = nullptr;
    if (!Open(s) || !Stage(s, true, UINT64(rowBytes) * rows, &st, &so, &cpu)) return false;
    auto* sb = static_cast<const uint8_t*>(src);
    if (tightSrc) memcpy(cpu, sb, rowBytes * rows);
    else for (size_t r = 0; r < rows; ++r) memcpy(cpu + r * rowBytes, sb + r * srcPitch, rowBytes);
    Use(s, d.res, D3D12_RESOURCE_STATE_COPY_DEST);
    if (tightDst) s.list->CopyBufferRegion(d.res, d.off, st, so, UINT64(rowBytes) * rows);
    else for (size_t r = 0; r < rows; ++r) s.list->CopyBufferRegion(d.res, d.off + r * dstPitch, st, so + r * rowBytes, rowBytes);
    return true;
  }

  if (kind == gpu::Copy::DeviceToHost) {
    Arg a;
    if (!ResolveLogged(src, &a.res, &a.off)) return false;
    std::lock_guard<std::mutex> l(s.mu);
    ID3D12Resource* st = nullptr;
    UINT64 so = 0;
    uint8_t* cpu = nullptr;
    if (!Open(s) || !Stage(s, false, UINT64(rowBytes) * rows, &st, &so, &cpu)) return false;
    Use(s, a.res, D3D12_RESOURCE_STATE_COPY_SOURCE);
    if (tightSrc) s.list->CopyBufferRegion(st, so, a.res, a.off, UINT64(rowBytes) * rows);
    else for (size_t r = 0; r < rows; ++r) s.list->CopyBufferRegion(st, so + r * rowBytes, a.res, a.off + r * srcPitch, rowBytes);
    s.reads.push_back({static_cast<uint8_t*>(dst), rows == 1 ? rowBytes : dstPitch, cpu, rowBytes, rows, s.submitted + 1});
    return true;
  }

  Arg d, a;
  if (!ResolveLogged(dst, &d.res, &d.off) || !ResolveLogged(src, &a.res, &a.off)) return false;
  if (d.res != a.res && tightDst && tightSrc) {
    std::lock_guard<std::mutex> l(s.mu);
    if (!Open(s)) return false;
    Use(s, a.res, D3D12_RESOURCE_STATE_COPY_SOURCE);
    Use(s, d.res, D3D12_RESOURCE_STATE_COPY_DEST);
    s.list->CopyBufferRegion(d.res, d.off, a.res, a.off, UINT64(rowBytes) * rows);
    return true;
  }
  // Padded rows, or within one buffer: the copy kernel, in pieces it can dispatch.
  if (d.off > UINT32_MAX || a.off > UINT32_MAX) return false;
  constexpr UINT64 kMaxRow = 8u << 20, kMaxRows = 65535;
  if (rows == 1 && rowBytes > kMaxRow) {
    for (UINT64 done = 0; done < rowBytes; done += kMaxRow) {
      Arg dd{d.res, d.off + done}, aa{a.res, a.off + done};
      CopyRows(gs, dd, kMaxRow, aa, kMaxRow, std::min<UINT64>(kMaxRow, rowBytes - done), 1);
    }
    return true;
  }
  if (rowBytes > kMaxRow) return false;
  for (UINT64 r = 0; r < rows; r += kMaxRows) {
    Arg dd{d.res, d.off + r * dstPitch}, aa{a.res, a.off + r * srcPitch};
    CopyRows(gs, dd, dstPitch, aa, srcPitch, rowBytes, std::min<UINT64>(kMaxRows, rows - r));
  }
  return true;
}

bool Copy1D(void* dst, const void* src, size_t bytes, gpu::Copy kind, GpuStream s) {
  return gpu_d3d12::Copy2D(dst, bytes, src, bytes, bytes, 1, kind, s);  // qualified: ADL also finds gpu::Copy2D
}

bool Memset2D(void* dst, size_t pitch, int value, size_t rowBytes, size_t rows, GpuStream s) {
  Arg d;
  if (!ResolveLogged(dst, &d.res, &d.off)) return false;
  if (rowBytes == 0 || rows == 0) return true;
  constexpr UINT64 kMaxRow = 8u << 20, kMaxRows = 65535;
  if (rows == 1 && rowBytes > kMaxRow) {
    for (UINT64 done = 0; done < rowBytes; done += kMaxRow)
      Fill(s, Arg{d.res, d.off + done}, kMaxRow, value, std::min<UINT64>(kMaxRow, rowBytes - done), 1);
    return true;
  }
  if (rowBytes > kMaxRow) return false;
  for (UINT64 r = 0; r < rows; r += kMaxRows)
    Fill(s, Arg{d.res, d.off + r * pitch}, pitch, value, rowBytes, std::min<UINT64>(kMaxRows, rows - r));
  return true;
}

bool Memset1D(void* dst, int value, size_t bytes, GpuStream s) { return Memset2D(dst, bytes, value, bytes, 1, s); }

// ------------------------------------------------------------------ kernels.h (forwarded by gpu_select.cpp)

namespace {
ColorConstants Color(const GpuImage& out, ColorParams cp, const Arg& o) {
  ColorConstants c = {};
  c.outOff = uint32_t(o.off);
  c.outPitch = uint32_t(out.pitch);
  c.w = uint32_t(out.width);
  c.h = uint32_t(out.height);
  c.cw = uint32_t((out.width + 1) / 2);
  c.ch = uint32_t((out.height + 1) / 2);
  SetColor(c, cp);
  return c;
}
}  // namespace

void LaunchNv12ToRgba(const uint8_t* y, int yPitch, const uint8_t* uv, int uvPitch, GpuImage& out, ColorParams cp,
                      GpuStream s) {
  Arg b[3];  // out, Y, UV
  if (!Args({out.ptr, y, uv}, b)) return;
  ColorConstants c = Color(out, cp, b[0]);
  c.yOff = uint32_t(b[1].off);
  c.uOff = uint32_t(b[2].off);
  c.vOff = c.uOff + 1;
  c.yPitch = uint32_t(yPitch);
  c.uPitch = c.vPitch = uint32_t(uvPitch);
  c.step = 2;
  Arg bufs[4] = {b[0], b[1], b[2], b[2]};
  Dispatch(s, kYuv420, &c, sizeof(c), bufs, 4, Groups(c.cw, 16), Groups(c.ch, 16));
}

void LaunchI420ToRgba(const uint8_t* y, int yPitch, const uint8_t* u, int uPitch, const uint8_t* v, int vPitch,
                      GpuImage& out, ColorParams cp, GpuStream s) {
  Arg b[4];  // out, Y, U, V
  if (!Args({out.ptr, y, u, v}, b)) return;
  ColorConstants c = Color(out, cp, b[0]);
  c.yOff = uint32_t(b[1].off);
  c.uOff = uint32_t(b[2].off);
  c.vOff = uint32_t(b[3].off);
  c.yPitch = uint32_t(yPitch);
  c.uPitch = uint32_t(uPitch);
  c.vPitch = uint32_t(vPitch);
  c.step = 1;
  Dispatch(s, kYuv420, &c, sizeof(c), b, 4, Groups(c.cw, 16), Groups(c.ch, 16));
}

void LaunchI422ToRgba(const uint8_t* y, int yPitch, const uint8_t* u, int uPitch, const uint8_t* v, int vPitch,
                      GpuImage& out, ColorParams cp, GpuStream s) {
  Arg b[4];
  if (!Args({out.ptr, y, u, v}, b)) return;
  ColorConstants c = Color(out, cp, b[0]);
  c.yOff = uint32_t(b[1].off);
  c.uOff = uint32_t(b[2].off);
  c.vOff = uint32_t(b[3].off);
  c.yPitch = uint32_t(yPitch);
  c.uPitch = uint32_t(uPitch);
  c.vPitch = uint32_t(vPitch);
  Dispatch(s, kI422, &c, sizeof(c), b, 4, Groups(c.cw, 16), Groups(c.h, 16));
}

void LaunchPacked422ToRgba(const uint8_t* src, int pitch, bool uyvy, GpuImage& out, ColorParams cp, GpuStream s) {
  Arg b[2];
  if (!Args({out.ptr, src}, b)) return;
  ColorConstants c = Color(out, cp, b[0]);
  c.yOff = uint32_t(b[1].off);
  c.yPitch = uint32_t(pitch);
  // YUY2: Y0 U Y1 V    UYVY: U Y0 V Y1
  c.yO = uyvy ? 1 : 0;
  c.uO = uyvy ? 0 : 1;
  c.vO = uyvy ? 2 : 3;
  Dispatch(s, kPacked422, &c, sizeof(c), b, 2, Groups(c.cw, 16), Groups(c.h, 16));
}

void LaunchBgraToRgba(const uint8_t* src, int pitch, bool bottomUp, GpuImage& out, GpuStream s) {
  Arg b[2];
  if (!Args({out.ptr, src}, b)) return;
  uint32_t c[8] = {uint32_t(b[1].off), uint32_t(b[0].off), uint32_t(pitch), uint32_t(out.pitch),
                   uint32_t(out.width), uint32_t(out.height), bottomUp ? 1u : 0u, 0};
  Dispatch(s, kBgra, c, sizeof(c), b, 2, Groups(out.width, 16), Groups(out.height, 16));
}

int LaunchFrameDiff(const GpuImage& a, const GpuImage& b, unsigned long long* result, GpuStream s) {
  int sw = a.width / kDiffStep, sh = a.height / kDiffStep;
  Arg r[3];  // result, a, b
  if (!Args({result, a.ptr, b.ptr}, r) || (r[0].off & 3)) return 0;
  Fill(s, r[0], 16, 0, 16, 1);
  uint32_t c[8] = {uint32_t(r[1].off), uint32_t(r[2].off), uint32_t(a.pitch), uint32_t(b.pitch),
                   uint32_t(sw),       uint32_t(sh),       uint32_t(kDiffStep), uint32_t(r[0].off)};
  Dispatch(s, kDiff, c, sizeof(c), r, 3, Groups(sw, 16), Groups(sh, 16));
  return sw * sh;
}

}  // namespace gpu_d3d12
