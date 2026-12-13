AMF SDK headers from https://github.com/GPUOpen-LibrariesAndSDKs/AMF (commit 57ee0cfb0e1a08d9041f77435653794c1b012be0, 2026-10-16), amf/public/include.
Only the headers VidBox uses: core/ (without VulkanAMF.h and D3D12AMF.h) and components/{Component,ComponentCaps,FRC}.h.
The runtime (amfrt64.dll) ships with the AMD graphics driver and is loaded at run time (src/platform/win32/vfx_amd.cpp).
MIT license: LICENSE.txt.
