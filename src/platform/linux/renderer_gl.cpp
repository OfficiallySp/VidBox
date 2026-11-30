// renderer.h on OpenGL (GLX) for the X11 host, with CUDA-OpenGL interop.
//
// The video texture is written by CUDA (cudaGraphicsGLRegisterImage) and drawn with the same Catmull-Rom scaler
// as the D3D11 renderer. Pacing: glXSwapBuffers with a swap interval of 1, then glFinish, so the engine loop
// runs once per refresh with at most one frame queued.
#include "renderer.h"
#include "common.h"
#include "host.h"

#include <GL/gl.h>
#include <GL/glext.h>
#include <GL/glx.h>
#include <X11/Xlib.h>
#include <X11/extensions/Xrandr.h>

#include <cuda_gl_interop.h>
#include <cuda_runtime.h>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace {

// GL 2.0+ entry points, loaded through glXGetProcAddress (libGL only exports the 1.x ABI).
struct GlFns {
  PFNGLCREATESHADERPROC CreateShader = nullptr;
  PFNGLSHADERSOURCEPROC ShaderSource = nullptr;
  PFNGLCOMPILESHADERPROC CompileShader = nullptr;
  PFNGLGETSHADERIVPROC GetShaderiv = nullptr;
  PFNGLGETSHADERINFOLOGPROC GetShaderInfoLog = nullptr;
  PFNGLDELETESHADERPROC DeleteShader = nullptr;
  PFNGLCREATEPROGRAMPROC CreateProgram = nullptr;
  PFNGLATTACHSHADERPROC AttachShader = nullptr;
  PFNGLLINKPROGRAMPROC LinkProgram = nullptr;
  PFNGLGETPROGRAMIVPROC GetProgramiv = nullptr;
  PFNGLGETPROGRAMINFOLOGPROC GetProgramInfoLog = nullptr;
  PFNGLDELETEPROGRAMPROC DeleteProgram = nullptr;
  PFNGLUSEPROGRAMPROC UseProgram = nullptr;
  PFNGLGETUNIFORMLOCATIONPROC GetUniformLocation = nullptr;
  PFNGLUNIFORM2FPROC Uniform2f = nullptr;
  PFNGLUNIFORM1IPROC Uniform1i = nullptr;
  PFNGLACTIVETEXTUREPROC ActiveTexture = nullptr;
  PFNGLGENVERTEXARRAYSPROC GenVertexArrays = nullptr;
  PFNGLBINDVERTEXARRAYPROC BindVertexArray = nullptr;
  PFNGLDELETEVERTEXARRAYSPROC DeleteVertexArrays = nullptr;
  PFNGLXSWAPINTERVALEXTPROC SwapIntervalEXT = nullptr;

  template <typename T>
  static bool Load(T& fn, const char* name) {
    fn = reinterpret_cast<T>(glXGetProcAddressARB(reinterpret_cast<const GLubyte*>(name)));
    return fn != nullptr;
  }

  bool LoadAll() {
    bool ok = Load(CreateShader, "glCreateShader") && Load(ShaderSource, "glShaderSource") &&
              Load(CompileShader, "glCompileShader") && Load(GetShaderiv, "glGetShaderiv") &&
              Load(GetShaderInfoLog, "glGetShaderInfoLog") && Load(DeleteShader, "glDeleteShader") &&
              Load(CreateProgram, "glCreateProgram") && Load(AttachShader, "glAttachShader") &&
              Load(LinkProgram, "glLinkProgram") && Load(GetProgramiv, "glGetProgramiv") &&
              Load(GetProgramInfoLog, "glGetProgramInfoLog") && Load(DeleteProgram, "glDeleteProgram") &&
              Load(UseProgram, "glUseProgram") && Load(GetUniformLocation, "glGetUniformLocation") &&
              Load(Uniform2f, "glUniform2f") && Load(Uniform1i, "glUniform1i") &&
              Load(ActiveTexture, "glActiveTexture") && Load(GenVertexArrays, "glGenVertexArrays") &&
              Load(BindVertexArray, "glBindVertexArray") && Load(DeleteVertexArrays, "glDeleteVertexArrays");
    Load(SwapIntervalEXT, "glXSwapIntervalEXT");  // optional
    return ok;
  }
};

// Same filter as renderer_d3d11.cpp: Catmull-Rom, widened when shrinking, exact at 1:1.
const char* kVs = R"(#version 130
out vec2 uv;
void main() {
  uv = vec2(float((gl_VertexID << 1) & 2), float(gl_VertexID & 2));
  gl_Position = vec4(uv * vec2(2.0, -2.0) + vec2(-1.0, 1.0), 0.0, 1.0);
}
)";

const char* kFs = R"(#version 130
in vec2 uv;
out vec4 color;
uniform sampler2D tex;
uniform vec2 srcSize;  // video texture size
uniform vec2 k;        // min(1, output / source) per axis
float CatmullRom(float x) {
  x = abs(x);
  if (x < 1.0) return (1.5 * x - 2.5) * x * x + 1.0;
  if (x < 2.0) return ((-0.5 * x + 2.5) * x - 4.0) * x + 2.0;
  return 0.0;
}
void main() {
  vec2 p = uv * srcSize - 0.5;
  vec2 r = 2.0 / k;
  ivec2 lo = ivec2(floor(p - r)) + 1, hi = ivec2(ceil(p + r)) - 1;
  ivec2 last = ivec2(srcSize) - 1;
  vec3 acc = vec3(0.0);
  float wsum = 0.0;
  for (int y = lo.y; y <= hi.y; ++y) {
    float wy = CatmullRom((float(y) - p.y) * k.y);
    if (wy == 0.0) continue;
    int sy = clamp(y, 0, last.y);
    for (int x = lo.x; x <= hi.x; ++x) {
      float w = CatmullRom((float(x) - p.x) * k.x) * wy;
      acc += texelFetch(tex, ivec2(clamp(x, 0, last.x), sy), 0).rgb * w;
      wsum += w;
    }
  }
  color = vec4(clamp(acc / wsum, 0.0, 1.0), 1.0);
}
)";

}  // namespace

struct Renderer::Impl {
  Display* dpy = nullptr;
  Window win = 0;
  GLXContext ctx = nullptr;
  GlFns gl;
  GLuint program = 0, vao = 0, tex = 0;
  GLint uSrcSize = -1, uK = -1, uTex = -1;
  cudaGraphicsResource* res = nullptr;
  int swapInterval = -100;
  int winW = 0, winH = 0;

  GLuint Compile(GLenum type, const char* src) {
    GLuint s = gl.CreateShader(type);
    gl.ShaderSource(s, 1, &src, nullptr);
    gl.CompileShader(s);
    GLint ok = 0;
    gl.GetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
      char log[2048] = {};
      gl.GetShaderInfoLog(s, sizeof(log), nullptr, log);
      LogF("renderer: shader compile failed: %s", log);
      gl.DeleteShader(s);
      return 0;
    }
    return s;
  }

  bool BuildProgram() {
    GLuint vs = Compile(GL_VERTEX_SHADER, kVs), fs = Compile(GL_FRAGMENT_SHADER, kFs);
    if (!vs || !fs) return false;
    program = gl.CreateProgram();
    gl.AttachShader(program, vs);
    gl.AttachShader(program, fs);
    gl.LinkProgram(program);
    gl.DeleteShader(vs);
    gl.DeleteShader(fs);
    GLint ok = 0;
    gl.GetProgramiv(program, GL_LINK_STATUS, &ok);
    if (!ok) {
      char log[2048] = {};
      gl.GetProgramInfoLog(program, sizeof(log), nullptr, log);
      LogF("renderer: program link failed: %s", log);
      return false;
    }
    uSrcSize = gl.GetUniformLocation(program, "srcSize");
    uK = gl.GetUniformLocation(program, "k");
    uTex = gl.GetUniformLocation(program, "tex");
    gl.GenVertexArrays(1, &vao);
    return true;
  }
};

Renderer::Renderer() : impl_(std::make_unique<Impl>()) {}
Renderer::~Renderer() { Shutdown(); }

bool Renderer::Init(VideoHost* host, std::string* err) {
  Impl& m = *impl_;
  m.dpy = static_cast<Display*>(host->NativeDisplay());
  m.win = Window(reinterpret_cast<uintptr_t>(host->NativeView()));
  if (!m.dpy || !m.win) { if (err) *err = "No X11 window to draw in"; return false; }
  XWindowAttributes wa{};
  XGetWindowAttributes(m.dpy, m.win, &wa);
  XVisualInfo tmpl{};
  tmpl.visualid = XVisualIDFromVisual(wa.visual);
  int n = 0;
  XVisualInfo* vi = XGetVisualInfo(m.dpy, VisualIDMask, &tmpl, &n);
  if (!vi) { if (err) *err = "No visual for the video window"; return false; }
  m.ctx = glXCreateContext(m.dpy, vi, nullptr, True);
  XFree(vi);
  if (!m.ctx || !glXMakeCurrent(m.dpy, m.win, m.ctx)) {
    if (err) *err = "Could not create an OpenGL context (is the NVIDIA driver installed?)";
    return false;
  }
  const char* vendor = reinterpret_cast<const char*>(glGetString(GL_VENDOR));
  const char* rendererName = reinterpret_cast<const char*>(glGetString(GL_RENDERER));
  adapterName_ = rendererName ? rendererName : "OpenGL";
  LogF("renderer: OpenGL %s, %s (%s)", reinterpret_cast<const char*>(glGetString(GL_VERSION)), adapterName_.c_str(),
       vendor ? vendor : "?");
  if (!m.gl.LoadAll()) { if (err) *err = "OpenGL 3.0 is required"; return false; }

  // The CUDA device that runs this OpenGL context: the video goes from CUDA to GL without leaving the GPU.
  unsigned int count = 0;
  int devices[4] = {};
  if (cudaGLGetDevices(&count, devices, 4, cudaGLDeviceListAll) != cudaSuccess || count == 0) {
    if (err)
      *err = "OpenGL is not running on the NVIDIA GPU (" + adapterName_ +
             "). On a laptop with two GPUs, start VidBox with __NV_PRIME_RENDER_OFFLOAD=1 "
             "__GLX_VENDOR_LIBRARY_NAME=nvidia.";
    return false;
  }
  gpuDevice_ = devices[0];
  cudaSetDevice(gpuDevice_);
  // FFmpeg's NVDEC shares the primary context and requires blocking-sync scheduling (fails harmlessly if the
  // context already exists).
  cudaSetDeviceFlags(cudaDeviceScheduleBlockingSync);
  cudaFree(nullptr);
  cudaDeviceProp prop{};
  if (cudaGetDeviceProperties(&prop, gpuDevice_) == cudaSuccess) adapterName_ = prop.name;

  const char* exts = glXQueryExtensionsString(m.dpy, DefaultScreen(m.dpy));
  tearing_ = exts && strstr(exts, "GLX_EXT_swap_control_tear");
  if (!m.BuildProgram()) { if (err) *err = "Could not build the video shader"; return false; }
  glDisable(GL_DEPTH_TEST);
  glDisable(GL_BLEND);
  LogF("renderer: CUDA device %d (%s), tearing %d", gpuDevice_, adapterName_.c_str(), int(tearing_));
  return true;
}

void Renderer::Shutdown() {
  Impl& m = *impl_;
  if (!m.ctx) return;
  glXMakeCurrent(m.dpy, m.win, m.ctx);
  if (m.res) { cudaGraphicsUnregisterResource(m.res); m.res = nullptr; }
  if (m.tex) { glDeleteTextures(1, &m.tex); m.tex = 0; }
  if (m.vao) { m.gl.DeleteVertexArrays(1, &m.vao); m.vao = 0; }
  if (m.program) { m.gl.DeleteProgram(m.program); m.program = 0; }
  glXMakeCurrent(m.dpy, None, nullptr);
  glXDestroyContext(m.dpy, m.ctx);
  m.ctx = nullptr;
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
  glViewport(0, 0, m.winW, m.winH);
  glClearColor(r, g, b, 1.0f);
  glClear(GL_COLOR_BUFFER_BIT);
}

Renderer::PresentResult Renderer::Present(bool vsync) {
  Impl& m = *impl_;
  int interval = vsync ? 1 : (tearing_ ? -1 : 0);
  if (interval != m.swapInterval && m.gl.SwapIntervalEXT) {
    m.gl.SwapIntervalEXT(m.dpy, m.win, interval);
    m.swapInterval = interval;
  }
  glXSwapBuffers(m.dpy, m.win);
  glFinish();  // wait for the swap: at most one frame in flight, like the D3D11 latency waitable
  return PresentResult::Ok;
}

bool Renderer::UploadVideo(const GpuImage& img, GpuStream stream) {
  Impl& m = *impl_;
  if (!img.Valid()) return false;
  if (!m.tex || videoW_ != img.width || videoH_ != img.height) {
    if (m.res) { cudaGraphicsUnregisterResource(m.res); m.res = nullptr; }
    if (m.tex) { glDeleteTextures(1, &m.tex); m.tex = 0; }
    videoW_ = videoH_ = 0;
    glGenTextures(1, &m.tex);
    glBindTexture(GL_TEXTURE_2D, m.tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, img.width, img.height, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
    if (cudaGraphicsGLRegisterImage(&m.res, m.tex, GL_TEXTURE_2D, cudaGraphicsRegisterFlagsWriteDiscard) !=
        cudaSuccess) {
      LogF("renderer: cudaGraphicsGLRegisterImage failed");
      return false;
    }
    videoW_ = img.width;
    videoH_ = img.height;
  }
  if (cudaGraphicsMapResources(1, &m.res, stream) != cudaSuccess) return false;
  cudaArray_t arr = nullptr;
  cudaGraphicsSubResourceGetMappedArray(&arr, m.res, 0, 0);
  cudaError_t e = cudaMemcpy2DToArrayAsync(arr, 0, 0, img.ptr, img.pitch, size_t(img.width) * 4, size_t(img.height),
                                           cudaMemcpyDeviceToDevice, stream);
  cudaGraphicsUnmapResources(1, &m.res, stream);
  if (e == cudaSuccess) hasVideo_ = true;
  return e == cudaSuccess;
}

void Renderer::DrawVideo(float x0, float y0, float x1, float y1) {
  Impl& m = *impl_;
  x0 = std::round(x0); y0 = std::round(y0); x1 = std::round(x1); y1 = std::round(y1);
  if (!hasVideo_ || !m.tex || !m.program || x1 <= x0 || y1 <= y0 || videoW_ <= 0 || videoH_ <= 0) return;
  // GL's window origin is the bottom left.
  glViewport(GLint(x0), GLint(m.winH - y1), GLsizei(x1 - x0), GLsizei(y1 - y0));
  m.gl.UseProgram(m.program);
  m.gl.ActiveTexture(GL_TEXTURE0);
  glBindTexture(GL_TEXTURE_2D, m.tex);
  m.gl.Uniform1i(m.uTex, 0);
  m.gl.Uniform2f(m.uSrcSize, float(videoW_), float(videoH_));
  m.gl.Uniform2f(m.uK, std::clamp((x1 - x0) / videoW_, 0.125f, 1.0f), std::clamp((y1 - y0) / videoH_, 0.125f, 1.0f));
  m.gl.BindVertexArray(m.vao);
  glDrawArrays(GL_TRIANGLES, 0, 3);
  m.gl.BindVertexArray(0);
  m.gl.UseProgram(0);
}

double Renderer::RefreshRate() {
  double now = NowSec();
  if (now - refreshQueried_ < 2.0) return refreshHz_;
  refreshQueried_ = now;
  Impl& m = *impl_;
  Window root = DefaultRootWindow(m.dpy);
  int cx = 0, cy = 0;
  Window child;
  XTranslateCoordinates(m.dpy, m.win, root, std::max(m.winW, 1) / 2, std::max(m.winH, 1) / 2, &cx, &cy, &child);
  XRRScreenResources* res = XRRGetScreenResourcesCurrent(m.dpy, root);
  if (!res) return refreshHz_;
  double best = 0;
  for (int i = 0; i < res->ncrtc && best == 0; ++i) {
    XRRCrtcInfo* ci = XRRGetCrtcInfo(m.dpy, res, res->crtcs[i]);
    if (!ci) continue;
    bool inside = ci->mode != None && cx >= ci->x && cy >= ci->y && cx < ci->x + int(ci->width) &&
                  cy < ci->y + int(ci->height);
    if (inside) {
      for (int k = 0; k < res->nmode; ++k) {
        const XRRModeInfo& mi = res->modes[k];
        if (mi.id != ci->mode || !mi.hTotal || !mi.vTotal) continue;
        double vTotal = mi.vTotal;
        if (mi.modeFlags & RR_DoubleScan) vTotal *= 2;
        if (mi.modeFlags & RR_Interlace) vTotal /= 2;
        best = double(mi.dotClock) / (double(mi.hTotal) * vTotal);
      }
    }
    XRRFreeCrtcInfo(ci);
  }
  XRRFreeScreenResources(res);
  if (best > 1) refreshHz_ = best;
  return refreshHz_;
}
