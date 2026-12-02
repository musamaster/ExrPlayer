cmake_minimum_required(VERSION 3.25)
project(DWABPlayer LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(EXR_PLAYER_ENABLE_CUDA "Enable CUDA DWAB decode/upload path" ON)
option(EXR_PLAYER_ENABLE_UE_OCIO "Use Unreal Engine's bundled OpenColorIO SDK for native viewer display transforms" ON)
set(EXR_PLAYER_DEPS_ROOT "${CMAKE_SOURCE_DIR}" CACHE PATH "Repository/dependency root containing vcpkg_installed")
set(EXR_PLAYER_UE_ENGINE_ROOT "C:/Program Files/Epic Games/UE_5.7/Engine" CACHE PATH "Unreal Engine root used for bundled OpenColorIO SDK")
set(EXR_PLAYER_DIRECTSTORAGE_NATIVE_DIR "${CMAKE_SOURCE_DIR}/native_player/third_party/DirectStorage/package/native" CACHE PATH "DirectStorage native SDK folder")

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

set(EXR_PLAYER_VCPKG_LIB_DIR "${EXR_PLAYER_DEPS_ROOT}/vcpkg_installed/x64-windows/lib")

set(EXR_PLAYER_UE_OCIO_DEPLOY "${EXR_PLAYER_UE_ENGINE_ROOT}/Source/ThirdParty/OpenColorIO/Deploy/OpenColorIO")
set(EXR_PLAYER_UE_OCIO_LIB_DIR "${EXR_PLAYER_UE_OCIO_DEPLOY}/lib/Win64/x64")
set(EXR_PLAYER_UE_IMATH_LIB "${EXR_PLAYER_UE_ENGINE_ROOT}/Source/ThirdParty/Imath/Deploy/Imath-3.1.12/VS2015/x64/lib/Imath-3_1.lib")
set(EXR_PLAYER_UE_ZLIB_LIB "${EXR_PLAYER_UE_ENGINE_ROOT}/Source/ThirdParty/zlib/1.3/lib/Win64/Release/zlibstatic.lib")
if(EXR_PLAYER_ENABLE_UE_OCIO
   AND EXISTS "${EXR_PLAYER_UE_OCIO_DEPLOY}/include/OpenColorIO/OpenColorIO.h"
   AND EXISTS "${EXR_PLAYER_UE_OCIO_LIB_DIR}/OpenColorIO.lib"
   AND EXISTS "${EXR_PLAYER_UE_IMATH_LIB}"
   AND EXISTS "${EXR_PLAYER_UE_ZLIB_LIB}")
  set(EXR_PLAYER_HAS_UE_OCIO ON)
endif()

if(EXISTS "${EXR_PLAYER_DIRECTSTORAGE_NATIVE_DIR}/include/dstorage.h"
   AND EXISTS "${EXR_PLAYER_DIRECTSTORAGE_NATIVE_DIR}/lib/x64/dstorage.lib"
   AND EXISTS "${EXR_PLAYER_DIRECTSTORAGE_NATIVE_DIR}/bin/x64/dstorage.dll"
   AND EXISTS "${EXR_PLAYER_DIRECTSTORAGE_NATIVE_DIR}/bin/x64/dstoragecore.dll")
  set(EXR_PLAYER_HAS_DIRECTSTORAGE ON)
endif()

set(EXR_PLAYER_COMMON_DEFINES
  UNICODE
  _UNICODE
  NOMINMAX
  WIN32_LEAN_AND_MEAN
  IMATH_DLL
  OPENEXR_DLL
)

set(OPENEXR_CORE_INTERNAL_DIR
  "${EXR_PLAYER_DEPS_ROOT}/vcpkg_installed/vcpkg/blds/openexr/src/v3.4.10-b0f6f6113a.clean/src/lib/OpenEXRCore"
)

function(configure_exr_player_target target_name)
  target_include_directories(${target_name} PRIVATE native_player/src)
  target_compile_definitions(${target_name} PRIVATE ${EXR_PLAYER_COMMON_DEFINES})
  target_compile_options(${target_name} PRIVATE $<$<COMPILE_LANGUAGE:CXX>:/EHsc>)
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

  if(EXR_PLAYER_HAS_DIRECTSTORAGE)
    target_compile_definitions(${target_name} PRIVATE EXR_PLAYER_HAS_DIRECTSTORAGE=1)
    target_include_directories(${target_name} PRIVATE "${EXR_PLAYER_DIRECTSTORAGE_NATIVE_DIR}/include")
    target_link_libraries(${target_name} PRIVATE "${EXR_PLAYER_DIRECTSTORAGE_NATIVE_DIR}/lib/x64/dstorage.lib")
    add_custom_command(TARGET ${target_name} POST_BUILD
      COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${EXR_PLAYER_DIRECTSTORAGE_NATIVE_DIR}/bin/x64/dstorage.dll"
        "${EXR_PLAYER_DIRECTSTORAGE_NATIVE_DIR}/bin/x64/dstoragecore.dll"
        "$<TARGET_FILE_DIR:${target_name}>"
    )
  else()
    target_compile_definitions(${target_name} PRIVATE EXR_PLAYER_HAS_DIRECTSTORAGE=0)
  endif()

  add_custom_command(TARGET ${target_name} POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
      $<TARGET_RUNTIME_DLLS:${target_name}>
      $<TARGET_FILE_DIR:${target_name}>
    COMMAND_EXPAND_LISTS
  )
endfunction()

function(configure_exr_player_ocio_target target_name)
  if(EXR_PLAYER_HAS_UE_OCIO)
    target_compile_definitions(${target_name} PRIVATE
      EXR_PLAYER_HAS_OCIO=1
      OpenColorIO_SKIP_IMPORTS
    )
    target_include_directories(${target_name} PRIVATE
      "${EXR_PLAYER_UE_OCIO_DEPLOY}/include"
    )
    target_link_libraries(${target_name} PRIVATE
      "${EXR_PLAYER_UE_OCIO_LIB_DIR}/libexpatMD.lib"
      "${EXR_PLAYER_UE_OCIO_LIB_DIR}/libminizip-ng.lib"
      "${EXR_PLAYER_UE_OCIO_LIB_DIR}/pystring.lib"
      "${EXR_PLAYER_UE_OCIO_LIB_DIR}/yaml-cpp.lib"
      "${EXR_PLAYER_UE_OCIO_LIB_DIR}/OpenColorIO.lib"
      "${EXR_PLAYER_UE_IMATH_LIB}"
      "${EXR_PLAYER_UE_ZLIB_LIB}"
    )
  else()
    target_compile_definitions(${target_name} PRIVATE EXR_PLAYER_HAS_OCIO=0)
  endif()
endfunction()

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

add_executable(bc6_copy_bench
  native_player/src/bc6_copy_bench.cpp
  native_player/src/d3d12_shared_ring.cpp
)
configure_exr_player_target(bc6_copy_bench)
add_custom_command(TARGET bc6_copy_bench POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
    "${CMAKE_SOURCE_DIR}/native_player/third_party/GPURealTimeBC6H/bin/compress.hlsl"
    "$<TARGET_FILE_DIR:bc6_copy_bench>/compress.hlsl"
)

add_executable(dds_copy_bench
  native_player/src/dds_copy_bench.cpp
  native_player/src/d3d12_shared_ring.cpp
  native_player/src/sequence_probe.cpp
)
configure_exr_player_target(dds_copy_bench)
add_custom_command(TARGET dds_copy_bench POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
    "${CMAKE_SOURCE_DIR}/native_player/third_party/GPURealTimeBC6H/bin/compress.hlsl"
    "$<TARGET_FILE_DIR:dds_copy_bench>/compress.hlsl"
)

add_executable(dds_vvvv_player
  native_player/src/dds_vvvv_player.cpp
  native_player/src/sequence_probe.cpp
)
configure_exr_player_target(dds_vvvv_player)
configure_exr_player_ocio_target(dds_vvvv_player)

add_executable(dwab_prepare_bench
  native_player/src/dwab_prepare_bench.cpp
  native_player/src/sequence_probe.cpp
)
configure_exr_player_target(dwab_prepare_bench)

add_executable(dwab_d3d12_stream_verify
  native_player/src/dwab_d3d12_stream_verify.cpp
)
configure_exr_player_target(dwab_d3d12_stream_verify)

add_executable(dwab_d3d12_stream_player
  native_player/src/dwab_d3d12_stream_player.cpp
)
configure_exr_player_target(dwab_d3d12_stream_player)
configure_exr_player_ocio_target(dwab_d3d12_stream_player)
