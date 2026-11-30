cmake_minimum_required(VERSION 3.24)
project(VidBox LANGUAGES C CXX CUDA)

# Builds VidBoxCore.dll: the engine (sources, decoding, frame generation, super resolution, pacing, input) behind
# the C API in src/vidbox_api.h. The app itself is the Avalonia UI in ui/VidBox.UI, which build.cmd publishes
# next to it.

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CUDA_STANDARD 17)
# Ada (RTX 40) and Blackwell (RTX 50) - the GPUs NVIDIA VFG supports.
set(CMAKE_CUDA_ARCHITECTURES 89 120)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL")

find_package(CUDAToolkit REQUIRED)

# WebRTC for the GLKVM's audio (libdatachannel + OpenSSL, installed by vcpkg from vcpkg.json; see build.cmd).
list(APPEND CMAKE_PREFIX_PATH ${CMAKE_SOURCE_DIR}/vcpkg_installed/x64-windows-static-md)
find_package(LibDataChannel CONFIG REQUIRED)

set(TP  ${CMAKE_SOURCE_DIR}/third_party)
set(VFX ${CMAKE_SOURCE_DIR}/sdk/vfx/VideoFX)
set(FFMPEG ${TP}/ffmpeg)

if(MSVC)
  add_compile_options($<$<COMPILE_LANGUAGE:CXX>:/W3> $<$<COMPILE_LANGUAGE:CXX>:/utf-8> $<$<COMPILE_LANGUAGE:CXX>:/MP>)
endif()

add_library(VidBoxCore SHARED
  src/vidbox_api.cpp
  src/core.cpp
  src/common.cpp
  src/settings.cpp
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
  ${VFX}/nvvfx/src/nvVideoEffectsProxy.cpp
  ${VFX}/nvvfx/src/nvCVImageProxy.cpp)

# Feature headers (installed by install_feature.ps1) live under features/<name>/include.
file(GLOB VFX_FEATURE_INCLUDES LIST_DIRECTORIES true ${VFX}/features/*/include)

target_include_directories(VidBoxCore PRIVATE
  src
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
  VIDBOX_VFX_SDK_DIR="${VIDBOX_SDK_FALLBACK}")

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
