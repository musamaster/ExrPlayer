cmake_minimum_required(VERSION 3.25)
project(DWABPlayer LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(EXR_PLAYER_ENABLE_CUDA "Enable CUDA tonemap path" ON)

if(EXR_PLAYER_ENABLE_CUDA)
  include(CheckLanguage)
  check_language(CUDA)
  if(CMAKE_CUDA_COMPILER)
    enable_language(CUDA)
    find_package(CUDAToolkit REQUIRED)
    set(EXR_PLAYER_HAS_CUDA ON)
  endif()
endif()

find_package(OpenEXR CONFIG REQUIRED)

add_executable(dwab_player WIN32
  native_player/src/d3d11_renderer.cpp
  native_player/src/main.cpp
  native_player/src/exr_loader.cpp
  native_player/src/exr_core_loader.cpp
  native_player/src/sequence_probe.cpp
)

target_include_directories(dwab_player PRIVATE native_player/src)
target_link_libraries(dwab_player PRIVATE OpenEXR::OpenEXR OpenEXR::OpenEXRCore comctl32 shlwapi ole32 user32 gdi32 winmm d3d11 dxgi d3dcompiler)
target_compile_definitions(dwab_player PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN IMATH_DLL OPENEXR_DLL)

add_custom_command(TARGET dwab_player POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
    $<TARGET_RUNTIME_DLLS:dwab_player>
    $<TARGET_FILE_DIR:dwab_player>
  COMMAND_EXPAND_LISTS
)

add_executable(minimal_player_simple WIN32
  native_player/src/d3d11_renderer.cpp
  native_player/src/minimal_player_simple.cpp
  native_player/src/playback_core.cpp
  native_player/src/exr_loader.cpp
  native_player/src/exr_core_loader.cpp
  native_player/src/sequence_probe.cpp
)

target_include_directories(minimal_player_simple PRIVATE native_player/src)
target_link_libraries(minimal_player_simple PRIVATE OpenEXR::OpenEXR OpenEXR::OpenEXRCore user32 gdi32 winmm d3d11 dxgi d3dcompiler)
target_compile_definitions(minimal_player_simple PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN IMATH_DLL OPENEXR_DLL)

add_custom_command(TARGET minimal_player_simple POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
    $<TARGET_RUNTIME_DLLS:minimal_player_simple>
    $<TARGET_FILE_DIR:minimal_player_simple>
  COMMAND_EXPAND_LISTS
)

if(EXR_PLAYER_HAS_CUDA)
  target_sources(dwab_player PRIVATE native_player/src/cuda_tonemap.cu)
  target_sources(minimal_player_simple PRIVATE native_player/src/cuda_tonemap.cu)
  target_sources(dwab_player PRIVATE native_player/src/cuda_dwab_decoder.cu)
  target_sources(minimal_player_simple PRIVATE native_player/src/cuda_dwab_decoder.cu)
  set_target_properties(dwab_player PROPERTIES CUDA_STANDARD 17 CUDA_STANDARD_REQUIRED ON)
  set_target_properties(minimal_player_simple PROPERTIES CUDA_STANDARD 17 CUDA_STANDARD_REQUIRED ON)
  target_compile_options(dwab_player PRIVATE $<$<COMPILE_LANGUAGE:CUDA>:--allow-unsupported-compiler>)
  target_compile_options(minimal_player_simple PRIVATE $<$<COMPILE_LANGUAGE:CUDA>:--allow-unsupported-compiler>)
  target_compile_definitions(dwab_player PRIVATE EXR_PLAYER_HAS_CUDA=1)
  target_compile_definitions(minimal_player_simple PRIVATE EXR_PLAYER_HAS_CUDA=1)
  target_include_directories(dwab_player PRIVATE vcpkg_installed/vcpkg/blds/openexr/src/v3.4.10-b0f6f6113a.clean/src/lib/OpenEXRCore)
  target_include_directories(minimal_player_simple PRIVATE vcpkg_installed/vcpkg/blds/openexr/src/v3.4.10-b0f6f6113a.clean/src/lib/OpenEXRCore)
  target_sources(dwab_player PRIVATE
    vcpkg_installed/vcpkg/blds/openexr/src/v3.4.10-b0f6f6113a.clean/src/lib/OpenEXRCore/internal_huf.c
    vcpkg_installed/vcpkg/blds/openexr/src/v3.4.10-b0f6f6113a.clean/src/lib/OpenEXRCore/memory.c
  )
  target_sources(minimal_player_simple PRIVATE
    vcpkg_installed/vcpkg/blds/openexr/src/v3.4.10-b0f6f6113a.clean/src/lib/OpenEXRCore/internal_huf.c
    vcpkg_installed/vcpkg/blds/openexr/src/v3.4.10-b0f6f6113a.clean/src/lib/OpenEXRCore/memory.c
  )
  target_link_libraries(dwab_player PRIVATE CUDA::cudart deflate)
  target_link_libraries(minimal_player_simple PRIVATE CUDA::cudart deflate)
else()
  target_sources(dwab_player PRIVATE native_player/src/cuda_stub.cpp)
  target_sources(minimal_player_simple PRIVATE native_player/src/cuda_stub.cpp)
  target_sources(dwab_player PRIVATE native_player/src/cuda_dwab_decoder_stub.cpp)
  target_sources(minimal_player_simple PRIVATE native_player/src/cuda_dwab_decoder_stub.cpp)
endif()

add_executable(decode_bench
  native_player/src/decode_bench.cpp
  native_player/src/exr_loader.cpp
  native_player/src/exr_core_loader.cpp
  native_player/src/sequence_probe.cpp
)

target_include_directories(decode_bench PRIVATE native_player/src)
target_link_libraries(decode_bench PRIVATE OpenEXR::OpenEXR OpenEXR::OpenEXRCore user32 winmm)
target_compile_definitions(decode_bench PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN IMATH_DLL OPENEXR_DLL)

add_executable(dwab_ac_huf_bench
  native_player/src/dwab_ac_huf_bench.cpp
  native_player/src/sequence_probe.cpp
  vcpkg_installed/vcpkg/blds/openexr/src/v3.4.10-b0f6f6113a.clean/src/lib/OpenEXRCore/internal_huf.c
  vcpkg_installed/vcpkg/blds/openexr/src/v3.4.10-b0f6f6113a.clean/src/lib/OpenEXRCore/memory.c
)

target_include_directories(dwab_ac_huf_bench PRIVATE
  native_player/src
  vcpkg_installed/vcpkg/blds/openexr/src/v3.4.10-b0f6f6113a.clean/src/lib/OpenEXRCore
)
target_link_libraries(dwab_ac_huf_bench PRIVATE OpenEXR::OpenEXR OpenEXR::OpenEXRCore user32 deflate)
target_compile_definitions(dwab_ac_huf_bench PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN IMATH_DLL OPENEXR_DLL)

if(EXR_PLAYER_HAS_CUDA)
  target_sources(decode_bench PRIVATE native_player/src/cuda_tonemap.cu)
  target_sources(decode_bench PRIVATE native_player/src/cuda_dwab_decoder.cu)
  target_sources(decode_bench PRIVATE
    vcpkg_installed/vcpkg/blds/openexr/src/v3.4.10-b0f6f6113a.clean/src/lib/OpenEXRCore/internal_huf.c
    vcpkg_installed/vcpkg/blds/openexr/src/v3.4.10-b0f6f6113a.clean/src/lib/OpenEXRCore/memory.c
  )
  target_include_directories(decode_bench PRIVATE vcpkg_installed/vcpkg/blds/openexr/src/v3.4.10-b0f6f6113a.clean/src/lib/OpenEXRCore)
  set_target_properties(decode_bench PROPERTIES CUDA_STANDARD 17 CUDA_STANDARD_REQUIRED ON)
  target_compile_options(decode_bench PRIVATE $<$<COMPILE_LANGUAGE:CUDA>:--allow-unsupported-compiler>)
  target_compile_definitions(decode_bench PRIVATE EXR_PLAYER_HAS_CUDA=1)
  target_link_libraries(decode_bench PRIVATE CUDA::cudart deflate)

  add_executable(cuda_dwab_bench
    native_player/src/cuda_dwab_bench.cu
    native_player/src/sequence_probe.cpp
  )
  target_include_directories(cuda_dwab_bench PRIVATE native_player/src)
  target_link_libraries(cuda_dwab_bench PRIVATE OpenEXR::OpenEXR OpenEXR::OpenEXRCore CUDA::cudart)
  target_compile_definitions(cuda_dwab_bench PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN IMATH_DLL OPENEXR_DLL)
  set_target_properties(cuda_dwab_bench PROPERTIES CUDA_STANDARD 17 CUDA_STANDARD_REQUIRED ON)
  target_compile_options(cuda_dwab_bench PRIVATE $<$<COMPILE_LANGUAGE:CUDA>:--allow-unsupported-compiler>)

  add_executable(cuda_dwab_stage_bench
    native_player/src/cuda_dwab_stage_bench.cu
    native_player/src/sequence_probe.cpp
  )
  target_include_directories(cuda_dwab_stage_bench PRIVATE native_player/src)
  target_link_libraries(cuda_dwab_stage_bench PRIVATE OpenEXR::OpenEXR OpenEXR::OpenEXRCore CUDA::cudart)
  target_compile_definitions(cuda_dwab_stage_bench PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN IMATH_DLL OPENEXR_DLL)
  set_target_properties(cuda_dwab_stage_bench PROPERTIES CUDA_STANDARD 17 CUDA_STANDARD_REQUIRED ON)
  target_compile_options(cuda_dwab_stage_bench PRIVATE $<$<COMPILE_LANGUAGE:CUDA>:--allow-unsupported-compiler>)

  add_executable(cuda_dwab_reconstruct_bench
    native_player/src/cuda_dwab_reconstruct_bench.cu
  )
  target_link_libraries(cuda_dwab_reconstruct_bench PRIVATE CUDA::cudart)
  set_target_properties(cuda_dwab_reconstruct_bench PROPERTIES CUDA_STANDARD 17 CUDA_STANDARD_REQUIRED ON)
  target_compile_options(cuda_dwab_reconstruct_bench PRIVATE $<$<COMPILE_LANGUAGE:CUDA>:--allow-unsupported-compiler>)

  add_executable(cuda_dwab_coeff_reconstruct_bench
    native_player/src/cuda_dwab_coeff_reconstruct_bench.cu
    native_player/src/sequence_probe.cpp
    vcpkg_installed/vcpkg/blds/openexr/src/v3.4.10-b0f6f6113a.clean/src/lib/OpenEXRCore/internal_huf.c
    vcpkg_installed/vcpkg/blds/openexr/src/v3.4.10-b0f6f6113a.clean/src/lib/OpenEXRCore/memory.c
  )
  target_include_directories(cuda_dwab_coeff_reconstruct_bench PRIVATE
    native_player/src
    vcpkg_installed/vcpkg/blds/openexr/src/v3.4.10-b0f6f6113a.clean/src/lib/OpenEXRCore
  )
  target_link_libraries(cuda_dwab_coeff_reconstruct_bench PRIVATE OpenEXR::OpenEXR OpenEXR::OpenEXRCore CUDA::cudart deflate user32)
  target_compile_definitions(cuda_dwab_coeff_reconstruct_bench PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN IMATH_DLL OPENEXR_DLL)
  set_target_properties(cuda_dwab_coeff_reconstruct_bench PROPERTIES CUDA_STANDARD 17 CUDA_STANDARD_REQUIRED ON)
  target_compile_options(cuda_dwab_coeff_reconstruct_bench PRIVATE $<$<COMPILE_LANGUAGE:CUDA>:--allow-unsupported-compiler>)

  add_executable(dwab_pipeline_bench
    native_player/src/dwab_pipeline_bench.cpp
    native_player/src/sequence_probe.cpp
    native_player/src/cuda_tonemap.cu
    native_player/src/cuda_dwab_decoder.cu
    vcpkg_installed/vcpkg/blds/openexr/src/v3.4.10-b0f6f6113a.clean/src/lib/OpenEXRCore/internal_huf.c
    vcpkg_installed/vcpkg/blds/openexr/src/v3.4.10-b0f6f6113a.clean/src/lib/OpenEXRCore/memory.c
  )
  target_include_directories(dwab_pipeline_bench PRIVATE
    native_player/src
    vcpkg_installed/vcpkg/blds/openexr/src/v3.4.10-b0f6f6113a.clean/src/lib/OpenEXRCore
  )
  target_link_libraries(dwab_pipeline_bench PRIVATE OpenEXR::OpenEXR OpenEXR::OpenEXRCore CUDA::cudart deflate user32)
  target_compile_definitions(dwab_pipeline_bench PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN IMATH_DLL OPENEXR_DLL EXR_PLAYER_HAS_CUDA=1)
  set_target_properties(dwab_pipeline_bench PROPERTIES CUDA_STANDARD 17 CUDA_STANDARD_REQUIRED ON)
  target_compile_options(dwab_pipeline_bench PRIVATE $<$<COMPILE_LANGUAGE:CUDA>:--allow-unsupported-compiler>)
else()
  target_sources(decode_bench PRIVATE native_player/src/cuda_stub.cpp)
  target_sources(decode_bench PRIVATE native_player/src/cuda_dwab_decoder_stub.cpp)
endif()
