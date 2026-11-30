#include "d3dproc.h"
#include "common.h"

#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>

#include <cstdlib>
#include <cstring>
#include <thread>

namespace {

// The shader's constant buffer (keep in sync with `cbuffer Params`).
struct Params {
  uint32_t width, height, format, pitch0;
  uint32_t off1, pitch1, off2, pitch2;
  float yScale, yOff, cScale, pad0;
  float rv, gu, gv, bu;
};
static_assert(sizeof(Params) == 64, "Params must match the HLSL constant buffer");

// Same coefficients as MakeCoeffs in kernels.cu.
void SetColor(Params& p, ColorParams cp) {
  if (cp.fullRange) { p.yScale = 1.0f; p.yOff = 0.0f; p.cScale = 1.0f; }
  else { p.yScale = 255.0f / 219.0f; p.yOff = 16.0f; p.cScale = 255.0f / 224.0f; }
  if (cp.bt709) { p.rv = 1.5748f; p.gu = -0.1873f; p.gv = -0.4681f; p.bu = 1.8556f; }
  else { p.rv = 1.402f; p.gu = -0.344136f; p.gv = -0.714136f; p.bu = 1.772f; }
}

// The CUDA kernels (kernels.cu) as compute shaders, one thread per output pixel. Values are 0..255 floats like the
// kernels, so both backends give the same pixels. Chroma is interpolated at the standard sample positions:
//   4:2:0 horizontally on the even luma column, vertically between the two rows (row 2cy sits 1/4 of the way from
//         chroma row cy toward cy-1, row 2cy+1 1/4 toward cy+1);
//   4:2:2 on the even luma column.
const char kProcHlsl[] = R"HLSL(
cbuffer Params : register(b0) {
  uint2 size;     // output size (FrameDiff: the sample grid)
  uint format;    // D3DProc::Layout: 0 NV12, 1 I420, 2 I422, 3 YUY2, 4 UYVY, 5 BGRX, 6 BGRX bottom-up
  uint pitch0;    // plane 0 (Y, or the packed / BGRX plane) starts at byte 0
  uint off1;      // plane 1: U, or NV12's interleaved UV
  uint pitch1;
  uint off2;      // plane 2: V
  uint pitch2;
  float yScale;
  float yOff;
  float cScale;
  float pad0;
  float rv;
  float gu;
  float gv;
  float bu;
};

ByteAddressBuffer src : register(t0);       // ConvertBuffer: the uploaded frame
Texture2D<float> lumaTex : register(t1);    // ConvertNv12Texture: R8 view of an NV12 texture
Texture2D<float2> chromaTex : register(t2); //                     R8G8 view
Texture2D<float4> imgA : register(t3);      // FrameDiff
Texture2D<float4> imgB : register(t4);
RWTexture2D<unorm float4> dst : register(u0);
RWByteAddressBuffer diffOut : register(u1); // FrameDiff: uint sum, uint count

uint Byte(uint off) {
  return (src.Load(off & ~3u) >> ((off & 3u) * 8u)) & 0xFFu;
}

float4 YuvToRgba(float y, float u, float v) {
  float Y = (y - yOff) * yScale;
  float U = (u - 128.0) * cScale;
  float V = (v - 128.0) * cScale;
  float3 rgb = float3(Y + rv * V, Y + gu * U + gv * V, Y + bu * U);
  return float4(floor(clamp(rgb, 0.0, 255.0) + 0.5) / 255.0, 1.0);
}

float2 Chroma420(int cx, int cy, bool fromTexture) {
  int cw = int(size.x + 1u) / 2, ch = int(size.y + 1u) / 2;
  cx = clamp(cx, 0, cw - 1);
  cy = clamp(cy, 0, ch - 1);
  if (fromTexture) return chromaTex.Load(int3(cx, cy, 0)) * 255.0;
  if (format == 0u) {
    uint o = off1 + uint(cy) * pitch1 + uint(cx) * 2u;
    return float2(Byte(o), Byte(o + 1u));
  }
  return float2(Byte(off1 + uint(cy) * pitch1 + uint(cx)), Byte(off2 + uint(cy) * pitch2 + uint(cx)));
}

float2 Interp420(uint2 p, bool fromTexture) {
  int cx = int(p.x >> 1), cy = int(p.y >> 1);
  int cyN = (p.y & 1u) != 0u ? cy + 1 : cy - 1;
  float2 c = lerp(Chroma420(cx, cy, fromTexture), Chroma420(cx, cyN, fromTexture), 0.25);
  if ((p.x & 1u) != 0u)
    c = 0.5 * (c + lerp(Chroma420(cx + 1, cy, fromTexture), Chroma420(cx + 1, cyN, fromTexture), 0.25));
  return c;
}

[numthreads(16, 16, 1)]
void ConvertBuffer(uint3 id : SV_DispatchThreadID) {
  if (id.x >= size.x || id.y >= size.y) return;
  uint x = id.x, y = id.y;
  bool odd = (x & 1u) != 0u;
  uint cx = x >> 1, nx = min(cx + 1u, (size.x + 1u) / 2u - 1u);  // this and the next chroma column (clamped)
  float4 o;
  if (format <= 1u) {                    // NV12, I420
    float2 c = Interp420(id.xy, false);
    o = YuvToRgba(Byte(y * pitch0 + x), c.x, c.y);
  } else if (format == 2u) {             // I422 (planar)
    float u = Byte(off1 + y * pitch1 + cx), v = Byte(off2 + y * pitch2 + cx);
    if (odd) {
      u = 0.5 * (u + Byte(off1 + y * pitch1 + nx));
      v = 0.5 * (v + Byte(off2 + y * pitch2 + nx));
    }
    o = YuvToRgba(Byte(y * pitch0 + x), u, v);
  } else if (format <= 4u) {             // YUY2: Y0 U Y1 V    UYVY: U Y0 V Y1
    bool uyvy = format == 4u;
    uint yo = uyvy ? 1u : 0u, uo = uyvy ? 0u : 1u, vo = uyvy ? 2u : 3u;
    uint m = y * pitch0 + cx * 4u, n = y * pitch0 + nx * 4u;
    float u = Byte(m + uo), v = Byte(m + vo);
    if (odd) {
      u = 0.5 * (u + Byte(n + uo));
      v = 0.5 * (v + Byte(n + vo));
    }
    o = YuvToRgba(Byte(m + yo + (odd ? 2u : 0u)), u, v);
  } else {                               // BGRX (Media Foundation RGB32), optionally bottom-up
    uint row = format == 6u ? size.y - 1u - y : y;
    uint p = row * pitch0 + x * 4u;
    o = float4(Byte(p + 2u), Byte(p + 1u), Byte(p), 255.0) / 255.0;
  }
  dst[id.xy] = o;
}

[numthreads(16, 16, 1)]
void ConvertNv12Texture(uint3 id : SV_DispatchThreadID) {
  if (id.x >= size.x || id.y >= size.y) return;
  float2 c = Interp420(id.xy, true);
  dst[id.xy] = YuvToRgba(lumaTex.Load(int3(id.xy, 0)) * 255.0, c.x, c.y);
}

// One sample every 4 pixels in x and y (kDiffStep in kernels.cu); size is the sample grid.
groupshared uint gSum[256];
groupshared uint gCount[256];

[numthreads(16, 16, 1)]
void FrameDiff(uint3 id : SV_DispatchThreadID, uint gi : SV_GroupIndex) {
  uint d = 0u, big = 0u;
  if (id.x < size.x && id.y < size.y) {
    int3 p = int3(id.xy * 4u, 0);
    int3 a = int3(round(imgA.Load(p).rgb * 255.0));
    int3 b = int3(round(imgB.Load(p).rgb * 255.0));
    int la = (a.r * 77 + a.g * 150 + a.b * 29) >> 8;
    int lb = (b.r * 77 + b.g * 150 + b.b * 29) >> 8;
    d = uint(abs(la - lb));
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
    diffOut.InterlockedAdd(0, gSum[0]);
    diffOut.InterlockedAdd(4, gCount[0]);
  }
}
)HLSL";
// shader-check: comp ConvertBuffer comp ConvertNv12Texture comp FrameDiff

template <typename T>
void SafeRelease(T*& p) {
  if (p) { p->Release(); p = nullptr; }
}

ID3D11ComputeShader* CompileCs(ID3D11Device* dev, const char* entry, std::string* err) {
  ID3DBlob *code = nullptr, *errors = nullptr;
  HRESULT hr = D3DCompile(kProcHlsl, sizeof(kProcHlsl) - 1, "d3dproc", nullptr, nullptr, entry, "cs_5_0",
                          D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors);
  if (FAILED(hr)) {
    std::string msg = errors ? static_cast<const char*>(errors->GetBufferPointer()) : "unknown error";
    LogF("d3dproc: compiling %s failed: %s", entry, msg.c_str());
    if (err) *err = std::string("Shader ") + entry + " failed to compile";
    SafeRelease(errors);
    return nullptr;
  }
  SafeRelease(errors);
  ID3D11ComputeShader* cs = nullptr;
  hr = dev->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &cs);
  code->Release();
  if (FAILED(hr)) {
    if (err) *err = std::string("CreateComputeShader ") + entry + " failed";
    return nullptr;
  }
  return cs;
}

// Maps a staging resource for reading. The caller holds GpuLock; it's released while the GPU catches up, so the other
// threads aren't held up by this wait.
bool MapRead(ID3D11DeviceContext* ctx, ID3D11Resource* res, D3D11_MAPPED_SUBRESOURCE* m) {
  ctx->Flush();
  double start = NowSec();
  for (;;) {
    HRESULT hr = ctx->Map(res, 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, m);
    if (hr != DXGI_ERROR_WAS_STILL_DRAWING) return SUCCEEDED(hr);
    double waited = NowSec() - start;
    if (waited > 0.5) return SUCCEEDED(ctx->Map(res, 0, D3D11_MAP_READ, 0, m));  // GPU hung? Block instead.
    GpuUnlock unlock;
    if (waited < 0.002) std::this_thread::yield();
    else Sleep(1);
  }
}

}  // namespace

D3DProc::~D3DProc() { Shutdown(); }

void D3DProc::Shutdown() {
  SafeRelease(convertBuffer_);
  SafeRelease(convertNv12_);
  SafeRelease(diff_);
  SafeRelease(params_);
  SafeRelease(uploadSrv_);
  SafeRelease(upload_);
  uploadSize_ = 0;
  SafeRelease(nv12Luma_);
  SafeRelease(nv12Chroma_);
  SafeRelease(nv12_);
  nv12W_ = nv12H_ = 0;
  SafeRelease(diffUav_);
  SafeRelease(diffBuf_);
  SafeRelease(diffStage_);
}

bool D3DProc::Init(std::string* err) {
  Shutdown();
  ID3D11Device* dev = GpuDevice();
  if (!dev) { if (err) *err = "No D3D11 device"; return false; }
  convertBuffer_ = CompileCs(dev, "ConvertBuffer", err);
  convertNv12_ = CompileCs(dev, "ConvertNv12Texture", err);
  diff_ = CompileCs(dev, "FrameDiff", err);
  if (!convertBuffer_ || !convertNv12_ || !diff_) { Shutdown(); return false; }

  D3D11_BUFFER_DESC bd = {};
  bd.ByteWidth = sizeof(Params);
  bd.Usage = D3D11_USAGE_DYNAMIC;
  bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
  bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
  bool ok = SUCCEEDED(dev->CreateBuffer(&bd, nullptr, &params_));

  bd = {};
  bd.ByteWidth = 16;
  bd.Usage = D3D11_USAGE_DEFAULT;
  bd.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
  bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
  ok = ok && SUCCEEDED(dev->CreateBuffer(&bd, nullptr, &diffBuf_));
  D3D11_UNORDERED_ACCESS_VIEW_DESC ud = {};
  ud.Format = DXGI_FORMAT_R32_TYPELESS;
  ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
  ud.Buffer.NumElements = 4;
  ud.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
  ok = ok && SUCCEEDED(dev->CreateUnorderedAccessView(diffBuf_, &ud, &diffUav_));
  bd = {};
  bd.ByteWidth = 16;
  bd.Usage = D3D11_USAGE_STAGING;
  bd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  ok = ok && SUCCEEDED(dev->CreateBuffer(&bd, nullptr, &diffStage_));
  if (!ok) {
    if (err) *err = "Could not create GPU buffers";
    Shutdown();
    return false;
  }

  // D3D11VA output is converted by reading the NV12 texture in a shader. Most GPUs allow it; check by trying.
  nv12Supported_ = EnsureNv12(64, 64);
  LogF("d3dproc: ready (NV12 shader input %s)", nv12Supported_ ? "supported" : "not supported");
  return true;
}

bool D3DProc::EnsureUpload(size_t bytes) {
  bytes = (bytes + 3) & ~size_t(3);
  if (upload_ && uploadSize_ >= bytes) return true;
  SafeRelease(uploadSrv_);
  SafeRelease(upload_);
  uploadSize_ = 0;
  size_t want = bytes + bytes / 8;  // headroom, so a slightly larger frame doesn't reallocate
  want = (want + 255) & ~size_t(255);
  D3D11_BUFFER_DESC bd = {};
  bd.ByteWidth = UINT(want);
  bd.Usage = D3D11_USAGE_DEFAULT;
  bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
  bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
  ID3D11Device* dev = GpuDevice();
  if (FAILED(dev->CreateBuffer(&bd, nullptr, &upload_))) return false;
  D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
  sd.Format = DXGI_FORMAT_R32_TYPELESS;
  sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFEREX;
  sd.BufferEx.NumElements = UINT(want / 4);
  sd.BufferEx.Flags = D3D11_BUFFEREX_SRV_FLAG_RAW;
  if (FAILED(dev->CreateShaderResourceView(upload_, &sd, &uploadSrv_))) {
    SafeRelease(upload_);
    return false;
  }
  uploadSize_ = want;
  return true;
}

bool D3DProc::EnsureNv12(unsigned w, unsigned h) {
  if (nv12_ && nv12W_ == w && nv12H_ == h) return true;
  SafeRelease(nv12Luma_);
  SafeRelease(nv12Chroma_);
  SafeRelease(nv12_);
  nv12W_ = nv12H_ = 0;
  ID3D11Device* dev = GpuDevice();
  D3D11_TEXTURE2D_DESC td = {};
  td.Width = w;
  td.Height = h;
  td.MipLevels = 1;
  td.ArraySize = 1;
  td.Format = DXGI_FORMAT_NV12;
  td.SampleDesc.Count = 1;
  td.Usage = D3D11_USAGE_DEFAULT;
  td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
  if (FAILED(dev->CreateTexture2D(&td, nullptr, &nv12_))) return false;
  D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
  sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
  sd.Texture2D.MipLevels = 1;
  sd.Format = DXGI_FORMAT_R8_UNORM;
  bool ok = SUCCEEDED(dev->CreateShaderResourceView(nv12_, &sd, &nv12Luma_));
  sd.Format = DXGI_FORMAT_R8G8_UNORM;
  ok = ok && SUCCEEDED(dev->CreateShaderResourceView(nv12_, &sd, &nv12Chroma_));
  if (!ok) {
    SafeRelease(nv12Luma_);
    SafeRelease(nv12Chroma_);
    SafeRelease(nv12_);
    return false;
  }
  nv12W_ = w;
  nv12H_ = h;
  return true;
}

void D3DProc::SetParams(const void* params, size_t size) {
  ID3D11DeviceContext* ctx = GpuContext();
  D3D11_MAPPED_SUBRESOURCE m;
  if (SUCCEEDED(ctx->Map(params_, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
    memcpy(m.pData, params, size);
    ctx->Unmap(params_, 0);
  }
}

void D3DProc::Dispatch(ID3D11ComputeShader* cs, unsigned w, unsigned h) {
  ID3D11DeviceContext* ctx = GpuContext();
  ctx->CSSetShader(cs, nullptr, 0);
  ctx->CSSetConstantBuffers(0, 1, &params_);
  ctx->Dispatch((w + 15) / 16, (h + 15) / 16, 1);
  // Unbind, so the images can be bound elsewhere (the renderer, frame generation) without conflicts.
  ID3D11ShaderResourceView* noSrv[5] = {};
  ID3D11UnorderedAccessView* noUav[2] = {};
  ctx->CSSetShaderResources(0, 5, noSrv);
  ctx->CSSetUnorderedAccessViews(0, 2, noUav, nullptr);
  ctx->CSSetShader(nullptr, nullptr, 0);
}

bool D3DProc::ConvertHost(const HostFrame& f, ColorParams cp, GpuImage& out) {
  if (!Ready() || f.width <= 0 || f.height <= 0 || !f.data[0]) return false;
  // The planes go into the upload buffer one after another, each at a 4-byte aligned offset.
  size_t off[3] = {}, bytes[3] = {}, total = 0;
  int planes = 0;
  for (int i = 0; i < 3 && f.data[i]; ++i) {
    off[i] = total;
    bytes[i] = size_t(std::abs(f.pitch[i])) * size_t(f.rows[i]);
    total = (total + bytes[i] + 3) & ~size_t(3);
    planes = i + 1;
  }
  if (!out.Alloc(f.width, f.height)) return false;

  Params p = {};
  p.width = uint32_t(f.width);
  p.height = uint32_t(f.height);
  p.format = uint32_t(f.layout);
  p.pitch0 = uint32_t(std::abs(f.pitch[0]));
  p.off1 = uint32_t(off[1]);
  p.pitch1 = uint32_t(std::abs(f.pitch[1]));
  p.off2 = uint32_t(off[2]);
  p.pitch2 = uint32_t(std::abs(f.pitch[2]));
  SetColor(p, cp);

  GpuLock lock;
  if (!EnsureUpload(total)) return false;
  ID3D11DeviceContext* ctx = GpuContext();
  for (int i = 0; i < planes; ++i) {
    if (!bytes[i]) continue;
    D3D11_BOX box = {UINT(off[i]), 0, 0, UINT(off[i] + bytes[i]), 1, 1};
    ctx->UpdateSubresource(upload_, 0, &box, f.data[i], 0, 0);
  }
  SetParams(&p, sizeof(p));
  ctx->CSSetShaderResources(0, 1, &uploadSrv_);
  ctx->CSSetUnorderedAccessViews(0, 1, &out.uav, nullptr);
  Dispatch(convertBuffer_, p.width, p.height);
  return true;
}

bool D3DProc::ConvertNv12Texture(ID3D11Texture2D* tex, unsigned index, int w, int h, ColorParams cp, GpuImage& out) {
  if (!Ready() || !nv12Supported_ || !tex || w <= 0 || h <= 0) return false;
  D3D11_TEXTURE2D_DESC d;
  tex->GetDesc(&d);
  if (d.Format != DXGI_FORMAT_NV12 || int(d.Width) < w || int(d.Height) < h || index >= d.ArraySize) return false;
  if (!out.Alloc(w, h)) return false;

  Params p = {};
  p.width = uint32_t(w);
  p.height = uint32_t(h);
  SetColor(p, cp);

  GpuLock lock;
  if (!EnsureNv12(d.Width, d.Height)) return false;
  ID3D11DeviceContext* ctx = GpuContext();
  // The decoder's surface goes back to FFmpeg's pool after this returns; the copy is queued before any later decode
  // into it (one immediate context: commands run in order).
  ctx->CopySubresourceRegion(nv12_, 0, 0, 0, 0, tex, D3D11CalcSubresource(0, index, d.MipLevels), nullptr);
  SetParams(&p, sizeof(p));
  ID3D11ShaderResourceView* srvs[2] = {nv12Luma_, nv12Chroma_};
  ctx->CSSetShaderResources(1, 2, srvs);
  ctx->CSSetUnorderedAccessViews(0, 1, &out.uav, nullptr);
  Dispatch(convertNv12_, p.width, p.height);
  return true;
}

int D3DProc::FrameDiff(const GpuImage& a, const GpuImage& b, unsigned long long result[2]) {
  result[0] = result[1] = 0;
  int sw = a.width / 4, sh = a.height / 4;
  if (!Ready() || !a.srv || !b.srv || sw <= 0 || sh <= 0) return 0;
  Params p = {};
  p.width = uint32_t(sw);
  p.height = uint32_t(sh);

  GpuLock lock;
  ID3D11DeviceContext* ctx = GpuContext();
  const UINT zero[4] = {};
  ctx->ClearUnorderedAccessViewUint(diffUav_, zero);
  SetParams(&p, sizeof(p));
  ID3D11ShaderResourceView* srvs[2] = {a.srv, b.srv};
  ctx->CSSetShaderResources(3, 2, srvs);
  ctx->CSSetUnorderedAccessViews(1, 1, &diffUav_, nullptr);
  Dispatch(diff_, p.width, p.height);
  ctx->CopyResource(diffStage_, diffBuf_);
  D3D11_MAPPED_SUBRESOURCE m;
  if (!MapRead(ctx, diffStage_, &m)) return 0;
  uint32_t v[2];
  memcpy(v, m.pData, sizeof(v));
  ctx->Unmap(diffStage_, 0);
  result[0] = v[0];
  result[1] = v[1];
  return sw * sh;
}

void D3DProc::Copy(const GpuImage& src, GpuImage& dst) {
  if (!src.tex || !dst.tex || src.width != dst.width || src.height != dst.height) return;
  GpuLock lock;
  GpuContext()->CopyResource(dst.tex, src.tex);
}

bool D3DProc::Fill(GpuImage& img, uint8_t value) {
  if (!img.uav) return false;
  float v = value / 255.0f;
  const float c[4] = {v, v, v, v};
  GpuLock lock;
  GpuContext()->ClearUnorderedAccessViewFloat(img.uav, c);
  return true;
}

bool D3DProc::ReadPixel(const GpuImage& img, int x, int y, uint8_t rgba[4]) {
  if (!img.tex || x < 0 || y < 0 || x >= img.width || y >= img.height) return false;
  D3D11_TEXTURE2D_DESC td = {};
  td.Width = 1;
  td.Height = 1;
  td.MipLevels = 1;
  td.ArraySize = 1;
  td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  td.SampleDesc.Count = 1;
  td.Usage = D3D11_USAGE_STAGING;
  td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  ID3D11Texture2D* stage = nullptr;
  if (FAILED(GpuDevice()->CreateTexture2D(&td, nullptr, &stage))) return false;
  bool ok = false;
  {
    GpuLock lock;
    ID3D11DeviceContext* ctx = GpuContext();
    D3D11_BOX box = {UINT(x), UINT(y), 0, UINT(x + 1), UINT(y + 1), 1};
    ctx->CopySubresourceRegion(stage, 0, 0, 0, 0, img.tex, 0, &box);
    D3D11_MAPPED_SUBRESOURCE m;
    if (MapRead(ctx, stage, &m)) {
      memcpy(rgba, m.pData, 4);
      ctx->Unmap(stage, 0);
      ok = true;
    }
  }
  stage->Release();
  return ok;
}
