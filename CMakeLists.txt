cmake_minimum_required(VERSION 3.25)
project(DWABPlayer LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(EXR_PLAYER_ENABLE_CUDA "Enable CUDA DWAB decode/upload path" ON)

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

set(EXR_PLAYER_VCPKG_LIB_DIR "${CMAKE_SOURCE_DIR}/vcpkg_installed/x64-windows/lib")

set(EXR_PLAYER_COMMON_DEFINES
  UNICODE
  _UNICODE
  NOMINMAX
  WIN32_LEAN_AND_MEAN
  IMATH_DLL
  OPENEXR_DLL
)

set(OPENEXR_CORE_INTERNAL_DIR
  "${CMAKE_SOURCE_DIR}/vcpkg_installed/vcpkg/blds/openexr/src/v3.4.10-b0f6f6113a.clean/src/lib/OpenEXRCore"
)

function(configure_exr_player_target target_name)
  target_include_directories(${target_name} PRIVATE native_player/src)
  target_compile_definitions(${target_name} PRIVATE ${EXR_PLAYER_COMMON_DEFINES})
  target_link_libraries(${target_name} PRIVATE
    OpenEXR::OpenEXR
    OpenEXR::OpenEXRCore
    user32
    gdi32
    winmm
    advapi32
    d3d11
    d3d12
    dxgi
    d3dcompiler
    avrt
  )

  if(EXR_PLAYER_HAS_CUDA)
    target_sources(${target_name} PRIVATE
      native_player/src/cuda_tonemap.cu
      native_player/src/cuda_dwab_decoder.cu
      "${OPENEXR_CORE_INTERNAL_DIR}/internal_huf.c"
      "${OPENEXR_CORE_INTERNAL_DIR}/memory.c"
    )
    target_include_directories(${target_name} PRIVATE "${OPENEXR_CORE_INTERNAL_DIR}")
    target_link_libraries(${target_name} PRIVATE CUDA::cudart "${EXR_PLAYER_VCPKG_LIB_DIR}/deflate.lib")
    target_compile_definitions(${target_name} PRIVATE EXR_PLAYER_HAS_CUDA=1)
    set_target_properties(${target_name} PROPERTIES CUDA_STANDARD 17 CUDA_STANDARD_REQUIRED ON)
    target_compile_options(${target_name} PRIVATE $<$<COMPILE_LANGUAGE:CUDA>:--allow-unsupported-compiler>)
  else()
    target_sources(${target_name} PRIVATE
      native_player/src/cuda_stub.cpp
      native_player/src/cuda_dwab_decoder_stub.cpp
    )
  endif()

  add_custom_command(TARGET ${target_name} POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
      $<TARGET_RUNTIME_DLLS:${target_name}>
      $<TARGET_FILE_DIR:${target_name}>
    COMMAND_EXPAND_LISTS
  )
endfunction()

add_executable(minimal_player_simple WIN32
  native_player/src/d3d11_renderer.cpp
  native_player/src/minimal_player_simple.cpp
  native_player/src/playback_core.cpp
  native_player/src/exr_loader.cpp
  native_player/src/exr_core_loader.cpp
  native_player/src/sequence_probe.cpp
)
configure_exr_player_target(minimal_player_simple)

add_executable(streamer_stress
  native_player/src/streamer_stress.cpp
  native_player/src/d3d11_renderer.cpp
  native_player/src/sequence_probe.cpp
)
configure_exr_player_target(streamer_stress)

add_executable(dwab_streamer
  native_player/src/streamer_stress.cpp
  native_player/src/d3d11_renderer.cpp
  native_player/src/sequence_probe.cpp
)
configure_exr_player_target(dwab_streamer)

add_executable(dwab_stream_inspect
  native_player/src/dwab_stream_inspect.cpp
)
configure_exr_player_target(dwab_stream_inspect)

add_executable(dwab_d3d12_streamer
  native_player/src/dwab_d3d12_streamer.cpp
  native_player/src/d3d12_shared_ring.cpp
  native_player/src/sequence_probe.cpp
)
configure_exr_player_target(dwab_d3d12_streamer)
add_custom_command(TARGET dwab_d3d12_streamer POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
    "${CMAKE_SOURCE_DIR}/native_player/third_party/GPURealTimeBC6H/bin/compress.hlsl"
    "$<TARGET_FILE_DIR:dwab_d3d12_streamer>/compress.hlsl"
)

add_executable(dwab_d3d12_stream_verify
  native_player/src/dwab_d3d12_stream_verify.cpp
)
configure_exr_player_target(dwab_d3d12_stream_verify)

add_executable(dwab_d3d12_stream_player
  native_player/src/dwab_d3d12_stream_player.cpp
)
configure_exr_player_target(dwab_d3d12_stream_player)
