# OpenXR headers

`openxr.h`, `openxr_platform.h` and `openxr_platform_defines.h` from the Khronos OpenXR SDK, release 1.1.63
(`OpenXR-SDK-release-1.1.63.tar.gz`, SHA-256 5b8dac0608f49498fe8e95f562fe6bcf0bc781e561f137348a8c251d06a88b6f),
unchanged. Apache-2.0 (LICENSE).

Only the headers: the VR build (`thirdparty/pcsx2-gs/compat/StereoXR.cpp`) opens the runtime's own loader,
`libopenxr_loader.so.1`, with dlopen at run time. The Steam Linux Runtime 4 container the Frame's games run in has it.
