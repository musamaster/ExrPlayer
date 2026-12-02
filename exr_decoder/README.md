# EXR Decoder

A C++17 library for CUDA decoding of scanline DWAB EXRs with RGB channels.
It outputs interleaved RGBA16F in the source color space, with opaque alpha.
The library has no dependency on DirectX, DirectStorage, Unreal, or a viewer.

## Build

Install a CUDA toolkit and a CMake-configured OpenEXR 3.4 package with
libdeflate. Obtain the matching OpenEXR source checkout for its private Huffman
helpers. Run this example from the repository root in a Visual Studio 2022
Developer PowerShell with CMake, Ninja, and `nvcc` on `PATH`.

```powershell
cmake -S exr_decoder -B build_decoder -G Ninja -DCMAKE_BUILD_TYPE=Release `
  -DCMAKE_PREFIX_PATH="C:/deps/vcpkg/installed/x64-windows" `
  -DEXR_DECODER_OPENEXR_SOURCE_DIR="C:/src/openexr-3.4.10"
cmake --build build_decoder --target exr_decoder
```

On Windows, the runtime DLLs from the dependency prefix must be available to
the application. For a build without CUDA, configure with
`-DEXR_DECODER_ENABLE_CUDA=OFF`. This builds API-compatible stubs that report
that GPU decoding is unavailable.

## Use from CMake

Enable C, C++, and CUDA in your parent project and link the library target.

```cmake
project(MyApp LANGUAGES C CXX CUDA)
add_subdirectory(exr_decoder)
add_executable(my_app main.cpp)
target_link_libraries(my_app PRIVATE exr_decoder::exr_decoder)
```

Include `<exr_decoder/cuda_dwab_decoder.h>`. For a single frame,
`LoadDwabFrameCuda(path, frame, error)` fills `frame.rgba_half` with CPU-readable
half-float bits. For a pipelined application,
`PrepareDwabFrameCudaInput` prepares a frame on worker threads, and
`ReconstructPreparedDwabFrameCudaDevice` reconstructs it into CUDA memory.
That device buffer belongs to the decoder. Consume or copy it on the same
CUDA device before the next call on that thread or before the thread exits.

The Huffman fallback uses code from OpenEXR. See
[OpenEXR's BSD-3-Clause license](LICENSE.OpenEXR).
