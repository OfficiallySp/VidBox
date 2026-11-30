#pragma once
// D3D11 backend: the pipeline's GPU work as compute shaders, on any D3D11 GPU (the CUDA backend uses kernels.cu).
// Converts decoder and capture card frames to RGBA, compares frames (repeated-frame detection) and copies images.
// Every method takes GpuLock itself and may be called from any thread.
#include "gpu.h"

#include <cstddef>
#include <cstdint>
#include <string>

struct ID3D11ComputeShader;
struct ID3D11Buffer;

class D3DProc {
 public:
  // Layout of a frame in host memory (keep in sync with `format` in the shader).
  enum class Layout { NV12 = 0, I420 = 1, I422 = 2, YUY2 = 3, UYVY = 4, BGRX = 5, BGRXBottomUp = 6 };

  // A frame in host memory, as up to three planes. Plane 0 is the Y (or packed) plane; NV12 has its interleaved UV
  // plane in plane 1. Each plane is read as `pitch * rows` bytes.
  struct HostFrame {
    Layout layout = Layout::NV12;
    int width = 0, height = 0;
    const uint8_t* data[3] = {};
    int pitch[3] = {};
    int rows[3] = {};
  };

  ~D3DProc();
  bool Init(std::string* err);  // on GpuDevice()
  void Shutdown();
  bool Ready() const { return convertBuffer_ != nullptr; }
  // NV12 textures can be read by shaders (needed for D3D11VA output); else the decoder uses software decoding.
  bool Nv12Supported() const { return nv12Supported_; }

  // Uploads a host frame and converts it to RGBA (out is resized to the frame).
  bool ConvertHost(const HostFrame& f, ColorParams cp, GpuImage& out);
  // Converts slice `index` of a D3D11VA NV12 texture (array). w x h is the picture; the texture may be larger.
  bool ConvertNv12Texture(ID3D11Texture2D* tex, unsigned index, int w, int h, ColorParams cp, GpuImage& out);
  // Compares a and b (same size) on a sparse grid, like LaunchFrameDiff: result[0] = sum of |luma diff|, result[1] =
  // samples that differ by more than 12. Waits for the GPU (without holding GpuLock). Returns the sample count.
  int FrameDiff(const GpuImage& a, const GpuImage& b, unsigned long long result[2]);
  // dst = src (same size).
  void Copy(const GpuImage& src, GpuImage& dst);

  // Test helpers (--selftest): fills every channel with `value`; reads one pixel back (waits for the GPU).
  bool Fill(GpuImage& img, uint8_t value);
  bool ReadPixel(const GpuImage& img, int x, int y, uint8_t rgba[4]);

 private:
  bool EnsureUpload(size_t bytes);
  bool EnsureNv12(unsigned w, unsigned h);
  void SetParams(const void* params, size_t size);
  void Dispatch(ID3D11ComputeShader* cs, unsigned w, unsigned h);

  ID3D11ComputeShader* convertBuffer_ = nullptr;
  ID3D11ComputeShader* convertNv12_ = nullptr;
  ID3D11ComputeShader* diff_ = nullptr;
  ID3D11Buffer* params_ = nullptr;

  ID3D11Buffer* upload_ = nullptr;  // raw (ByteAddressBuffer) copy of a host frame
  ID3D11ShaderResourceView* uploadSrv_ = nullptr;
  size_t uploadSize_ = 0;

  bool nv12Supported_ = false;
  ID3D11Texture2D* nv12_ = nullptr;  // copy of one decoder slice, readable by shaders
  ID3D11ShaderResourceView* nv12Luma_ = nullptr;
  ID3D11ShaderResourceView* nv12Chroma_ = nullptr;
  unsigned nv12W_ = 0, nv12H_ = 0;

  ID3D11Buffer* diffBuf_ = nullptr;
  ID3D11UnorderedAccessView* diffUav_ = nullptr;
  ID3D11Buffer* diffStage_ = nullptr;
};
