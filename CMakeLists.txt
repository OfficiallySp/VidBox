cmake_minimum_required(VERSION 3.24)

# The native library must load on every macOS the .NET 10 app runs on.
if(CMAKE_HOST_SYSTEM_NAME STREQUAL "Darwin" AND NOT CMAKE_OSX_DEPLOYMENT_TARGET)
  set(CMAKE_OSX_DEPLOYMENT_TARGET "13.0" CACHE STRING "Minimum macOS version")
endif()

project(VidBox LANGUAGES C CXX)

# Builds VidBoxCore (VidBoxCore.dll / libVidBoxCore.so / libVidBoxCore.dylib): the engine (sources, decoding, frame
# generation, super resolution, pacing, input) behind the C API in src/vidbox_api.h. The app itself is the Avalonia
# UI in ui/VidBox.UI, which build.cmd / build.sh publish next to it.
#
# Engine backends (VIDBOX_ENGINE):
#   windows      the full engine: D3D11, Media Foundation, WASAPI, WinHTTP. Windows only. Two GPU paths (src/gpu.h),
#                both always built, picked at run time: CUDA on NVIDIA (NVDEC, CUDA kernels, NVIDIA Video Effects
#                SDK) and D3D11 on any GPU (D3D11VA, compute shaders, AMD AMF frame generation).
#   unsupported  the C API with settings and state only, no video (src/platform/engine_unsupported.cpp). The
#                default on macOS and Linux until their backends are ported; see docs/PORTING.md.

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_VISIBILITY_PRESET hidden)   # only VB_API functions are exported (GCC/Clang)
set(CMAKE_VISIBILITY_INLINES_HIDDEN ON)

if(WIN32)
  set(VIDBOX_ENGINE_DEFAULT windows)
else()
  set(VIDBOX_ENGINE_DEFAULT unsupported)
endif()
set(VIDBOX_ENGINE ${VIDBOX_ENGINE_DEFAULT} CACHE STRING "Engine backend: windows or unsupported")
set_property(CACHE VIDBOX_ENGINE PROPERTY STRINGS windows unsupported)
if(VIDBOX_ENGINE STREQUAL "windows" AND NOT WIN32)
  message(FATAL_ERROR "VIDBOX_ENGINE=windows needs a Windows build (D3D11, Media Foundation, WASAPI, WinHTTP).")
endif()
message(STATUS "VidBox engine backend: ${VIDBOX_ENGINE}")

set(TP ${CMAKE_SOURCE_DIR}/third_party)

# Sources every backend shares (portable C++20 only).
set(VIDBOX_COMMON_SOURCES
  src/common.cpp
  src/settings.cpp)
if(WIN32)
  list(APPEND VIDBOX_COMMON_SOURCES src/platform/platform_win32.cpp)
else()
  list(APPEND VIDBOX_COMMON_SOURCES src/platform/platform_posix.cpp)
endif()

if(MSVC)
  add_compile_options($<$<COMPILE_LANGUAGE:CXX>:/W3> $<$<COMPILE_LANGUAGE:CXX>:/utf-8> $<$<COMPILE_LANGUAGE:CXX>:/MP>)
else()
  add_compile_options($<$<COMPILE_LANGUAGE:CXX>:-Wall> $<$<COMPILE_LANGUAGE:CXX>:-Wextra>)
endif()

# =================================================================================================== windows
if(VIDBOX_ENGINE STREQUAL "windows")
  set(CMAKE_CUDA_STANDARD 17)
  # Ada (RTX 40) and Blackwell (RTX 50) - the GPUs NVIDIA VFG supports.
  set(CMAKE_CUDA_ARCHITECTURES 89 120)
  enable_language(CUDA)
  set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL")

  find_package(CUDAToolkit REQUIRED)

  # WebRTC for the GLKVM's audio (libdatachannel + OpenSSL, installed by vcpkg from vcpkg.json; see build.cmd).
  list(APPEND CMAKE_PREFIX_PATH ${CMAKE_SOURCE_DIR}/vcpkg_installed/x64-windows-static-md)
  find_package(LibDataChannel CONFIG REQUIRED)

  set(VFX ${CMAKE_SOURCE_DIR}/sdk/vfx/VideoFX)
  set(FFMPEG ${TP}/ffmpeg)

  # NVIDIA Video Effects SDK: optional. Without it (it needs an NVIDIA NGC account to download) the engine builds
  # without NVIDIA frame generation and super resolution; AMD frame generation (AMF, headers in third_party/amf,
  # runtime in the AMD driver) doesn't need it.
  file(GLOB VFX_FG_HEADER ${VFX}/features/*/include/nvVFXVideoFrameGeneration.h)
  file(GLOB VFX_SR_HEADER ${VFX}/features/*/include/nvVFXVideoSuperRes.h)
  if(EXISTS ${VFX}/nvvfx/include/nvVideoEffects.h AND VFX_FG_HEADER AND VFX_SR_HEADER)
    set(VIDBOX_HAVE_NVVFX 1)
    set(VFX_SOURCES ${VFX}/nvvfx/src/nvVideoEffectsProxy.cpp ${VFX}/nvvfx/src/nvCVImageProxy.cpp)
  else()
    set(VIDBOX_HAVE_NVVFX 0)
    set(VFX_SOURCES)
    message(WARNING "NVIDIA Video Effects SDK (with the frame generation and super resolution features) not found in "
                    "${VFX}: building without NVIDIA frame generation and super resolution. See README.md.")
  endif()

  add_library(VidBoxCore SHARED
    ${VIDBOX_COMMON_SOURCES}
    src/vidbox_api.cpp
    src/core.cpp
    src/net.cpp
    src/kvm.cpp
    src/capture.cpp
    src/audio.cpp
    src/kvmaudio.cpp
    src/decoder.cpp
    src/kernels.cu
    src/vfx.cpp
    src/pipeline.cpp
    src/renderer.cpp
    src/input.cpp
    src/gpu.cpp
    src/d3dproc.cpp
    src/amdfg.cpp
    ${VFX_SOURCES})

  # Feature headers (installed by install_feature.ps1) live under features/<name>/include.
  file(GLOB VFX_FEATURE_INCLUDES LIST_DIRECTORIES true ${VFX}/features/*/include)

  target_include_directories(VidBoxCore PRIVATE
    src
    ${TP}
    ${TP}/json
    ${FFMPEG}/include
    ${VFX}/nvvfx/include
    ${VFX_FEATURE_INCLUDES})

  # Dev builds fall back to this checkout's SDK folder when there is no vfx\ next to the exe.
  # Distributable builds (build.cmd --release) turn this off so no local path ends up in the DLL.
  option(VIDBOX_USE_LOCAL_SDK "Fall back to the SDK in this checkout at run time" ON)
  if(VIDBOX_USE_LOCAL_SDK)
    set(VIDBOX_SDK_FALLBACK "${VFX}")
  else()
    set(VIDBOX_SDK_FALLBACK "")
  endif()

  target_compile_definitions(VidBoxCore PRIVATE
    UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS
    VIDBOX_VFX_SDK_DIR="${VIDBOX_SDK_FALLBACK}"
    VIDBOX_HAVE_NVVFX=${VIDBOX_HAVE_NVVFX})

  target_link_libraries(VidBoxCore PRIVATE
    d3d11 dxgi d3dcompiler winhttp crypt32 winmm
    mfplat mf mfreadwrite mfuuid ole32
    CUDA::cudart_static
    LibDataChannel::LibDataChannel
    ${FFMPEG}/lib/avcodec.lib
    ${FFMPEG}/lib/avutil.lib)

  # FFmpeg runtime DLLs next to VidBoxCore.dll (the UI build copies them next to the exe).
  file(GLOB FFMPEG_DLLS ${FFMPEG}/bin/*.dll)
  add_custom_command(TARGET VidBoxCore POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different ${FFMPEG_DLLS} $<TARGET_FILE_DIR:VidBoxCore>)

# =================================================================================================== unsupported
else()
  # No GPU SDKs, FFmpeg or vcpkg packages needed: a fresh clone builds this with just CMake and a C++20 compiler.
  add_library(VidBoxCore SHARED
    ${VIDBOX_COMMON_SOURCES}
    src/platform/engine_unsupported.cpp)
  target_include_directories(VidBoxCore PRIVATE src ${TP}/json)
  if(WIN32)
    target_compile_definitions(VidBoxCore PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
    target_link_libraries(VidBoxCore PRIVATE crypt32 shell32 ole32)
  endif()
endif()

# libVidBoxCore.so / .dylib / VidBoxCore.dll in the build folder's root, where the UI project looks for it.
set_target_properties(VidBoxCore PROPERTIES
  LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
  RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
  # The app loads it by path from its own folder; keep the install name relocatable on macOS.
  INSTALL_NAME_DIR "@rpath"
  BUILD_WITH_INSTALL_RPATH ON)
