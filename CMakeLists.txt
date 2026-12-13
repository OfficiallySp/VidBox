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
# Engine (VIDBOX_ENGINE):
#   native       the engine, with this platform's backends:
#                  Windows  D3D12, Media Foundation, WASAPI, WinHTTP, and one of two GPU paths picked at startup:
#                             CUDA + NVDEC, NVIDIA Video Effects (optional), DLSS Neural Rendering (NGX, optional)
#                             D3D12 compute + D3D12VA, AMD frame generation (AMF FRC, headers in third_party/amf)
#                  Linux    OpenGL/GLX on X11, V4L2, miniaudio, OpenSSL, CUDA + NVDEC, NVIDIA Video Effects (optional)
#                  macOS    Metal, AVFoundation, miniaudio, OpenSSL, VideoToolbox (decode, frame rate conversion,
#                           super resolution)
#   unsupported  the C API with settings and state only, no video (src/platform/engine_unsupported.cpp)
#
# Dependencies (build.cmd / build.sh provide them):
#   FFmpeg          VIDBOX_FFMPEG_DIR (include/, lib/; bin/ on Windows). Default: third_party/ffmpeg on Windows,
#                   third_party/ffmpeg-<os>-<arch> elsewhere (scripts/build-ffmpeg.sh builds a minimal LGPL one).
#   libdatachannel  and OpenSSL from vcpkg (vcpkg.json), in vcpkg_installed/<VIDBOX_VCPKG_TRIPLET>.
#   CUDA Toolkit    Windows and Linux.
#   NVIDIA VFX SDK  Optional. Windows: sdk/vfx/VideoFX. Linux: VIDBOX_NVVFX_DIR. Without it there is no NVIDIA frame
#                   generation or super resolution.
#   NVIDIA NGX SDK  Windows, optional: VIDBOX_NGX_DIR (default sdk/ngx: include/ and lib/ from NVIDIA's DLSS SDK).
#                   Without it, DLSS Neural Rendering is left out.
#   miniaudio       Linux and macOS, downloaded at configure time.

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_VISIBILITY_PRESET hidden)   # only VB_API functions are exported (GCC/Clang)
set(CMAKE_VISIBILITY_INLINES_HIDDEN ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

set(VIDBOX_ENGINE native CACHE STRING "Engine: native or unsupported")
set_property(CACHE VIDBOX_ENGINE PROPERTY STRINGS native unsupported)
if(VIDBOX_ENGINE STREQUAL "windows")  # older name
  set(VIDBOX_ENGINE native CACHE STRING "Engine: native or unsupported" FORCE)
endif()
message(STATUS "VidBox engine: ${VIDBOX_ENGINE}")

if(WIN32)
  set(VIDBOX_OS windows)
elseif(APPLE)
  set(VIDBOX_OS macos)
else()
  set(VIDBOX_OS linux)
endif()
if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64|ARM64)$" OR CMAKE_OSX_ARCHITECTURES STREQUAL "arm64")
  set(VIDBOX_ARCH arm64)
else()
  set(VIDBOX_ARCH x64)
endif()

set(TP ${CMAKE_SOURCE_DIR}/third_party)
set(SRC ${CMAKE_SOURCE_DIR}/src)

# Sources every engine shares (portable C++20 only).
set(VIDBOX_COMMON_SOURCES src/common.cpp src/settings.cpp)
if(WIN32)
  list(APPEND VIDBOX_COMMON_SOURCES src/platform/win32/platform_win32.cpp)
else()
  list(APPEND VIDBOX_COMMON_SOURCES src/platform/posix/platform_posix.cpp)
endif()

if(MSVC)
  add_compile_options($<$<COMPILE_LANGUAGE:CXX>:/W3> $<$<COMPILE_LANGUAGE:CXX>:/utf-8> $<$<COMPILE_LANGUAGE:CXX>:/MP>)
else()
  add_compile_options($<$<COMPILE_LANGUAGE:CXX,OBJCXX>:-Wall> $<$<COMPILE_LANGUAGE:CXX,OBJCXX>:-Wextra>
                      $<$<COMPILE_LANGUAGE:CXX,OBJCXX>:-Wno-unused-parameter>)
endif()

# =================================================================================================== unsupported
if(VIDBOX_ENGINE STREQUAL "unsupported")
  # No GPU SDKs, FFmpeg or vcpkg packages needed: a fresh clone builds this with just CMake and a C++20 compiler.
  add_library(VidBoxCore SHARED ${VIDBOX_COMMON_SOURCES} src/platform/engine_unsupported.cpp
              $<$<NOT:$<PLATFORM_ID:Windows>>:${SRC}/platform/posix/secret_none.cpp>)
  target_include_directories(VidBoxCore PRIVATE src ${TP}/json)
  if(WIN32)
    target_compile_definitions(VidBoxCore PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
    target_link_libraries(VidBoxCore PRIVATE crypt32 shell32 ole32)
  endif()

# =================================================================================================== native
else()
  if(APPLE)
    enable_language(OBJC OBJCXX)
    set(VIDBOX_GPU metal)
  else()
    set(VIDBOX_GPU cuda)
    set(CMAKE_CUDA_STANDARD 17)
    # Ada (RTX 40) and Blackwell (RTX 50) - the GPUs NVIDIA VFG supports.
    if(NOT DEFINED CMAKE_CUDA_ARCHITECTURES)
      set(CMAKE_CUDA_ARCHITECTURES 89 120)
    endif()
    enable_language(CUDA)
    find_package(CUDAToolkit REQUIRED)
  endif()

  # ---- vcpkg packages (libdatachannel, OpenSSL)
  if(WIN32)
    set(VIDBOX_VCPKG_TRIPLET_DEFAULT x64-windows-static-md)
  elseif(APPLE)
    set(VIDBOX_VCPKG_TRIPLET_DEFAULT ${VIDBOX_ARCH}-osx)
  else()
    set(VIDBOX_VCPKG_TRIPLET_DEFAULT ${VIDBOX_ARCH}-linux-pic)
  endif()
  set(VIDBOX_VCPKG_TRIPLET ${VIDBOX_VCPKG_TRIPLET_DEFAULT} CACHE STRING "vcpkg triplet of vcpkg_installed/<triplet>")
  set(VCPKG_PREFIX ${CMAKE_SOURCE_DIR}/vcpkg_installed/${VIDBOX_VCPKG_TRIPLET})
  list(APPEND CMAKE_PREFIX_PATH ${VCPKG_PREFIX})
  set(OPENSSL_ROOT_DIR ${VCPKG_PREFIX})
  find_package(OpenSSL REQUIRED)
  find_package(LibDataChannel CONFIG REQUIRED)

  # ---- FFmpeg
  if(WIN32)
    set(VIDBOX_FFMPEG_DIR_DEFAULT ${TP}/ffmpeg)
  else()
    set(VIDBOX_FFMPEG_DIR_DEFAULT ${TP}/ffmpeg-${VIDBOX_OS}-${VIDBOX_ARCH})
  endif()
  set(VIDBOX_FFMPEG_DIR ${VIDBOX_FFMPEG_DIR_DEFAULT} CACHE PATH "FFmpeg with include/ and lib/")
  if(NOT EXISTS ${VIDBOX_FFMPEG_DIR}/include/libavcodec/avcodec.h)
    message(FATAL_ERROR "FFmpeg not found in ${VIDBOX_FFMPEG_DIR}. See README (Windows) or run scripts/build-ffmpeg.sh.")
  endif()
  find_library(VIDBOX_AVCODEC NAMES avcodec PATHS ${VIDBOX_FFMPEG_DIR}/lib NO_DEFAULT_PATH REQUIRED)
  find_library(VIDBOX_AVUTIL NAMES avutil PATHS ${VIDBOX_FFMPEG_DIR}/lib NO_DEFAULT_PATH REQUIRED)

  set(VIDBOX_ENGINE_SOURCES
    src/vidbox_api.cpp
    src/core.cpp
    src/kvm.cpp
    src/kvmaudio.cpp
    src/net_common.cpp
    src/capture_common.cpp
    src/audio_common.cpp
    src/decoder.cpp
    src/pipeline.cpp
    src/gpu/gpu_image.cpp)

  # ---- per platform
  set(VIDBOX_VFX_INCLUDES "")
  if(WIN32)
    set(VFX ${CMAKE_SOURCE_DIR}/sdk/vfx/VideoFX)
    list(APPEND VIDBOX_ENGINE_SOURCES
      src/platform/win32/host_win32.cpp
      src/platform/win32/renderer_d3d12.cpp
      src/platform/win32/net_winhttp.cpp
      src/platform/win32/capture_mf.cpp
      src/platform/win32/audio_wasapi.cpp
      src/platform/win32/keymap_win32.cpp
      src/gpu/gpu_cuda.cpp
      src/gpu/kernels.cu
      src/platform/win32/gpu_d3d12.cpp
      src/platform/win32/gpu_select.cpp
      src/vfx_select.cpp
      src/platform/win32/vfx_amd.cpp)
    list(APPEND VIDBOX_VFX_INCLUDES ${TP})  # amf/ (AMD AMF headers)
    if(EXISTS ${VFX}/nvvfx/include/nvVideoEffects.h)
      list(APPEND VIDBOX_ENGINE_SOURCES
        src/vfx_nvidia.cpp
        ${VFX}/nvvfx/src/nvVideoEffectsProxy.cpp
        ${VFX}/nvvfx/src/nvCVImageProxy.cpp)
      # Feature headers (installed by install_feature.ps1) live under features/<name>/include.
      file(GLOB VFX_FEATURE_INCLUDES LIST_DIRECTORIES true ${VFX}/features/*/include)
      list(APPEND VIDBOX_VFX_INCLUDES ${VFX}/nvvfx/include ${VFX_FEATURE_INCLUDES})
      set(VIDBOX_HAVE_NVVFX ON)
    else()
      message(STATUS "NVIDIA Video Effects: off (no SDK in ${VFX}, see README)")
      set(VFX "")
    endif()
    # DLSS Neural Rendering through NGX, when NVIDIA's NGX SDK (from the DLSS SDK) is present.
    set(VIDBOX_NGX_DIR ${CMAKE_SOURCE_DIR}/sdk/ngx CACHE PATH "NVIDIA NGX SDK (DLSS SDK include/ and lib/)")
    set(VIDBOX_NGX_LIB ${VIDBOX_NGX_DIR}/lib/Windows_x86_64/x64/nvsdk_ngx_d.lib)
    if(EXISTS ${VIDBOX_NGX_DIR}/include/nvsdk_ngx.h AND EXISTS ${VIDBOX_NGX_LIB})
      message(STATUS "DLSS Neural Rendering: NGX SDK at ${VIDBOX_NGX_DIR}")
      list(APPEND VIDBOX_ENGINE_SOURCES src/platform/win32/nr_ngx.cpp)
      list(APPEND VIDBOX_VFX_INCLUDES ${VIDBOX_NGX_DIR}/include)
      set(VIDBOX_HAVE_NGX ON)
    else()
      message(STATUS "DLSS Neural Rendering: off (no NGX SDK in ${VIDBOX_NGX_DIR}, see README)")
      list(APPEND VIDBOX_ENGINE_SOURCES src/nr_none.cpp)
    endif()
  elseif(APPLE)
    list(APPEND VIDBOX_ENGINE_SOURCES
      src/platform/macos/host_cocoa.mm
      src/platform/macos/renderer_metal.mm
      src/platform/macos/gpu_metal.mm
      src/platform/macos/capture_avf.mm
      src/platform/macos/vfx_apple.mm
      src/platform/macos/secret_keychain.mm
      src/nr_none.cpp
      src/platform/macos/keymap_mac.cpp
      src/platform/posix/net_openssl.cpp
      src/platform/posix/audio_miniaudio.cpp)
  else()
    list(APPEND VIDBOX_ENGINE_SOURCES
      src/platform/linux/host_x11.cpp
      src/platform/linux/renderer_gl.cpp
      src/platform/linux/capture_v4l2.cpp
      src/platform/linux/keymap_evdev.cpp
      src/platform/linux/secret_libsecret.cpp
      src/nr_none.cpp
      src/platform/posix/net_openssl.cpp
      src/platform/posix/audio_miniaudio.cpp
      src/gpu/gpu_cuda.cpp
      src/gpu/kernels.cu
      src/vfx_select.cpp)
    # NVIDIA's Linux Video Effects SDK, when present (its features are optional on Linux).
    set(VIDBOX_NVVFX_DIR "" CACHE PATH "NVIDIA Video Effects SDK for Linux (optional)")
    if(VIDBOX_NVVFX_DIR AND EXISTS ${VIDBOX_NVVFX_DIR}/include/nvVideoEffects.h)
      set(VFX ${VIDBOX_NVVFX_DIR})
      list(APPEND VIDBOX_ENGINE_SOURCES src/vfx_nvidia.cpp)
      file(GLOB VFX_FEATURE_INCLUDES LIST_DIRECTORIES true ${VFX}/features/*/include)
      set(VIDBOX_VFX_INCLUDES ${VFX}/include ${VFX_FEATURE_INCLUDES})
      set(VIDBOX_HAVE_NVVFX ON)
    else()
      set(VFX "")
    endif()
  endif()

  add_library(VidBoxCore SHARED ${VIDBOX_COMMON_SOURCES} ${VIDBOX_ENGINE_SOURCES})
  target_include_directories(VidBoxCore PRIVATE src ${TP}/json ${VIDBOX_FFMPEG_DIR}/include ${VIDBOX_VFX_INCLUDES})
  # vcpkg names the (static) library LibDataChannel::LibDataChannel; upstream's static build is ...Static.
  if(TARGET LibDataChannel::LibDataChannelStatic)
    set(VIDBOX_DATACHANNEL LibDataChannel::LibDataChannelStatic)
  else()
    set(VIDBOX_DATACHANNEL LibDataChannel::LibDataChannel)
  endif()
  target_link_libraries(VidBoxCore PRIVATE ${VIDBOX_DATACHANNEL} OpenSSL::SSL OpenSSL::Crypto
                        ${VIDBOX_AVCODEC} ${VIDBOX_AVUTIL})

  # Dev builds fall back to this checkout's NVIDIA SDK folder when there is no vfx/ next to the app.
  # Distributable builds (--release) turn this off so no local path ends up in the library.
  option(VIDBOX_USE_LOCAL_SDK "Fall back to the SDK in this checkout at run time" ON)
  if(VIDBOX_USE_LOCAL_SDK AND VFX)
    set(VIDBOX_SDK_FALLBACK "${VFX}")
  else()
    set(VIDBOX_SDK_FALLBACK "")
  endif()
  target_compile_definitions(VidBoxCore PRIVATE VIDBOX_VFX_SDK_DIR="${VIDBOX_SDK_FALLBACK}")
  if(VIDBOX_GPU STREQUAL "cuda")
    target_compile_definitions(VidBoxCore PRIVATE VIDBOX_GPU_CUDA)
    target_link_libraries(VidBoxCore PRIVATE CUDA::cudart_static)
  endif()
  if(VIDBOX_HAVE_NVVFX)
    target_compile_definitions(VidBoxCore PRIVATE VIDBOX_HAVE_NVVFX)
  endif()

  if(WIN32)
    target_compile_definitions(VidBoxCore PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS
                               VIDBOX_GPU_D3D12 VIDBOX_HAVE_AMF)
    target_link_libraries(VidBoxCore PRIVATE
      d3d12 d3d11 dxgi d3dcompiler winhttp crypt32 winmm mfplat mf mfreadwrite mfuuid ole32 shell32)
    if(VIDBOX_HAVE_NGX)
      target_link_libraries(VidBoxCore PRIVATE ${VIDBOX_NGX_LIB} advapi32 version)
    endif()
    # FFmpeg runtime DLLs next to VidBoxCore.dll (the UI build copies them next to the exe).
    file(GLOB FFMPEG_RUNTIME ${VIDBOX_FFMPEG_DIR}/bin/*.dll)
  else()
    include(FetchContent)
    if(POLICY CMP0169)
      cmake_policy(SET CMP0169 OLD)  # FetchContent_Populate: miniaudio is header-only, nothing to add_subdirectory
    endif()
    FetchContent_Declare(miniaudio
      URL https://github.com/mackron/miniaudio/archive/refs/tags/0.11.21.tar.gz
      DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
    FetchContent_GetProperties(miniaudio)
    if(NOT miniaudio_POPULATED)
      FetchContent_Populate(miniaudio)
    endif()
    target_include_directories(VidBoxCore PRIVATE ${miniaudio_SOURCE_DIR})
    find_package(Threads REQUIRED)
    target_link_libraries(VidBoxCore PRIVATE Threads::Threads ${CMAKE_DL_LIBS})

    if(APPLE)
      target_link_libraries(VidBoxCore PRIVATE
        "-framework Foundation" "-framework AppKit" "-framework QuartzCore" "-framework Metal"
        "-framework CoreVideo" "-framework CoreMedia" "-framework VideoToolbox" "-framework AVFoundation"
        "-framework Accelerate" "-framework CoreAudio" "-framework AudioToolbox" "-framework CoreFoundation"
        "-framework Security" "-framework IOSurface" "-framework ApplicationServices")
      target_compile_options(VidBoxCore PRIVATE $<$<COMPILE_LANGUAGE:OBJCXX,OBJC>:-fobjc-arc>
                             $<$<COMPILE_LANGUAGE:OBJCXX,OBJC>:-Werror=objc-method-access>)
      set_target_properties(VidBoxCore PROPERTIES INSTALL_RPATH "@loader_path" BUILD_RPATH "@loader_path")
      file(GLOB FFMPEG_RUNTIME ${VIDBOX_FFMPEG_DIR}/lib/libav*.[0-9]*.dylib)
    else()
      find_package(X11 REQUIRED)
      find_package(OpenGL REQUIRED)  # libGL: OpenGL plus GLX (present with every NVIDIA driver)
      if(NOT X11_Xi_FOUND OR NOT X11_Xrandr_FOUND)
        message(FATAL_ERROR "libXi and libXrandr development files are required (libxi-dev libxrandr-dev).")
      endif()
      target_link_libraries(VidBoxCore PRIVATE X11::X11 X11::Xi X11::Xrandr OpenGL::GL)
      # libsecret (the desktop's password store) is loaded at run time if present; only its headers are needed.
      find_package(PkgConfig)
      if(PKG_CONFIG_FOUND)
        pkg_check_modules(LIBSECRET IMPORTED_TARGET libsecret-1)
      endif()
      if(LIBSECRET_FOUND)
        target_include_directories(VidBoxCore PRIVATE ${LIBSECRET_INCLUDE_DIRS})
        target_compile_definitions(VidBoxCore PRIVATE VIDBOX_HAVE_LIBSECRET)
      else()
        message(WARNING "libsecret-1 headers not found: \"Remember password\" will be unavailable (libsecret-1-dev).")
      endif()
      if(VIDBOX_HAVE_NVVFX)
        find_library(VIDBOX_NVVFX_LIB NAMES VideoFX NVVideoEffects PATHS ${VFX}/lib NO_DEFAULT_PATH REQUIRED)
        find_library(VIDBOX_NVCV_LIB NAMES NVCVImage PATHS ${VFX}/lib NO_DEFAULT_PATH REQUIRED)
        target_link_libraries(VidBoxCore PRIVATE ${VIDBOX_NVVFX_LIB} ${VIDBOX_NVCV_LIB})
      endif()
      # FFmpeg and the NVIDIA runtime are found next to the library (and in vfx/lib).
      set_target_properties(VidBoxCore PROPERTIES INSTALL_RPATH "$ORIGIN:$ORIGIN/vfx/lib"
                                                  BUILD_RPATH "$ORIGIN:$ORIGIN/vfx/lib")
      file(GLOB FFMPEG_RUNTIME ${VIDBOX_FFMPEG_DIR}/lib/libav*.so.[0-9]*)
      list(FILTER FFMPEG_RUNTIME EXCLUDE REGEX "\\.so\\.[0-9]+\\.")  # the soname files only
    endif()
  endif()

  if(FFMPEG_RUNTIME)
    add_custom_command(TARGET VidBoxCore POST_BUILD
      COMMAND ${CMAKE_COMMAND} -E copy_if_different ${FFMPEG_RUNTIME} $<TARGET_FILE_DIR:VidBoxCore>)
  endif()
endif()

# libVidBoxCore.so / .dylib / VidBoxCore.dll in the build folder's root, where the UI project looks for it.
set_target_properties(VidBoxCore PROPERTIES
  LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
  RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
  INSTALL_NAME_DIR "@rpath"
  BUILD_WITH_INSTALL_RPATH ON)
